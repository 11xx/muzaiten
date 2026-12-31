#include "domain/PairProtocol.h"
#include "core/StartupTiming.h"
#include "domain/CoreSchema.h"
#include "domain/PortableReadBarrier.h"

#include "domain/FileCapturesSql.h"
#include "domain/GenerationLease.h"
#include "domain/CoreGraph.h"
#include "domain/HistoryRecords.h"
#include "domain/binding/BindingWriter.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

constexpr auto decodeBudget = 4 * CatalogueBatch::maxBytes;
constexpr std::size_t maxDiagnostic = 240;
// Invalidations that share one receipt commit and one settlement commit.
constexpr RowId maxSettlementBatch = 256;
constexpr std::size_t maxSettlementBytes = 4 * 1024 * 1024;

[[noreturn]] void recovery(std::string message)
{
    fail(CoreErrorCode::RecoveryRequired, std::move(message));
}

std::string token()
{
    return native::randomUuidV4();
}

const Value::Array &list(const Value &value, std::string_view name)
{
    const auto *items = get<Value::Array>(member(value, name));
    if (!items) recovery("Malformed pair payload");
    return *items;
}

Value arrayOf(auto... fields)
{
    Value::Array array;
    array.reserve(sizeof...(fields));
    (array.push_back(std::move(fields)), ...);
    return Value{std::move(array)};
}

Bytes encodeScope(const CoreInvalidation &scope)
{
    Value::Array links, annotations, aliases, holdings;
    for (const auto &key : scope.links) {
        const auto *entity = std::get_if<EntityTarget>(&key.to);
        links.push_back(arrayOf(stringValue(key.from), stringValue(key.relation),
            Value{bool(entity)}, stringValue(entity ? entity->id : std::get<LiteralTarget>(key.to).text)));
    }
    for (const auto &key : scope.annotations)
        annotations.push_back(arrayOf(stringValue(key.listener), stringValue(key.subject), stringValue(key.kind)));
    for (const auto &alias : scope.aliases)
        aliases.push_back(arrayOf(Value{alias.relation == AliasRelation::SameListener}, stringValue(alias.id)));
    for (const auto &id : scope.holdings) holdings.push_back(stringValue(id));
    auto body = object();
    setMember(body, "links", Value{std::move(links)});
    setMember(body, "annotations", Value{std::move(annotations)});
    setMember(body, "aliases", Value{std::move(aliases)});
    setMember(body, "holdings", Value{std::move(holdings)});
    if (scope.trust) {
        setMember(body, "origin", stringValue(scope.trust->origin));
        setMember(body, "trusted", Value{scope.trust->trusted});
    }
    return encodeRecord(body);
}

const Value::Array &tuple(const Value &value, std::size_t size)
{
    const auto *parts = get<Value::Array>(&value);
    if (!parts || parts->size() != size) recovery("Malformed pair tuple");
    return *parts;
}

bool boolean(const Value &value)
{
    if (const auto *result = get<bool>(&value)) return *result;
    recovery("Malformed pair boolean");
}

CoreInvalidation decodeScope(ByteView raw)
{
    const auto body = decodeRecord(raw, decodeBudget);
    CoreInvalidation scope;
    for (const auto &link : list(body, "links")) {
        const auto &parts = tuple(link, 4);
        LinkKey key{std::string(asText(parts[0])), std::string(asText(parts[1])), EntityTarget{}};
        if (boolean(parts[2])) key.to = EntityTarget{std::string(asText(parts[3]))};
        else key.to = LiteralTarget{std::string(asText(parts[3]))};
        scope.links.push_back(std::move(key));
    }
    for (const auto &annotation : list(body, "annotations")) {
        const auto &parts = tuple(annotation, 3);
        scope.annotations.push_back({std::string(asText(parts[0])), std::string(asText(parts[1])),
            std::string(asText(parts[2]))});
    }
    for (const auto &alias : list(body, "aliases")) {
        const auto &parts = tuple(alias, 2);
        scope.aliases.push_back({boolean(parts[0]) ? AliasRelation::SameListener : AliasRelation::SameAs,
            std::string(asText(parts[1]))});
    }
    for (const auto &id : list(body, "holdings")) scope.holdings.emplace_back(asText(id));
    if (const auto origin = textMember(body, "origin"); !origin.empty()) {
        const auto *trusted = member(body, "trusted");
        if (!trusted) recovery("Missing pair trust state");
        scope.trust.emplace(std::string(origin), boolean(*trusted));
    }
    return scope;
}

Value encodeRecords(const std::vector<CatalogueItem> &items)
{
    Value::Array records;
    records.reserve(items.size());
    for (const auto &item : items) {
        if (static_cast<unsigned>(item.kind) >= static_cast<unsigned>(RecordKind::Count))
            fail(CoreErrorCode::Rejected, "Unknown observation record kind");
        if (item.kind == Ext) fail(CoreErrorCode::Unrouted, "Observation extensions require document routing");
        records.push_back(arrayOf(stringValue(recordName(item.kind)), Value{item.body}));
    }
    return Value{std::move(records)};
}

Bytes encodeObservation(const MixedObservation &observation)
{
    const auto &batch = observation.catalogue;
    if (batch.carrier != Carrier::Mhm && batch.carrier != Carrier::Mlb)
        fail(CoreErrorCode::Rejected, "Observation requires a history or bundle carrier");
    if (batch.profile != ValueProfile::Core && batch.profile != ValueProfile::Muzaiten)
        fail(CoreErrorCode::Rejected, "Unknown observation profile");
    checkIdentity(observation.requiredRecording, "recording");
    if (batch.records.empty() || observation.history.empty())
        fail(CoreErrorCode::Rejected, "Observation requires both scoped passages");

    auto body = object();
    setMember(body, "bundle", Value{batch.carrier == Carrier::Mlb});
    setMember(body, "muzaiten", Value{batch.profile == ValueProfile::Muzaiten});
    setMember(body, "origin", stringValue(batch.origin));
    setMember(body, "generation", stringValue(batch.exportGeneration));
    setMember(body, "playlist", stringValue(batch.playlist));
    setMember(body, "recording", stringValue(observation.requiredRecording));
    setMember(body, "catalogue", encodeRecords(batch.records));
    setMember(body, "history", encodeRecords(observation.history));
    return encodeRecord(body);
}

std::vector<CatalogueItem> decodeRecords(const Value &body, std::string_view key)
{
    const auto &records = list(body, key);
    std::vector<CatalogueItem> result;
    result.reserve(records.size());
    for (const auto &entry : records) {
        const auto &parts = tuple(entry, 2);
        const auto *raw = get<Bytes>(&parts[1]);
        if (!raw) recovery("Malformed observation record");
        result.push_back({recordKind(asText(parts[0])), *raw});
    }
    return result;
}

MixedObservation decodeObservation(ByteView raw)
{
    const auto body = decodeRecord(raw, decodeBudget);
    const auto *bundle = member(body, "bundle");
    const auto *profile = member(body, "muzaiten");
    if (!bundle || !profile) recovery("Malformed observation provenance");
    return {{boolean(*bundle) ? Carrier::Mlb : Carrier::Mhm, std::string(textMember(body, "origin")),
        std::string(textMember(body, "generation")), std::string(textMember(body, "playlist")),
        boolean(*profile) ? ValueProfile::Muzaiten : ValueProfile::Core, decodeRecords(body, "catalogue")},
        std::string(textMember(body, "recording")), decodeRecords(body, "history")};
}

struct EventRef {
    RowId seq, coreFrontier, state;
    bool coreChanged;
    std::string token;
};

struct Event {
    EventRef ref;
    Bytes request, effect;
};

EventRef eventRef(const Query &row)
{
    return {row.integer(0), row.integer(1), row.integer(2), row.integer(3) != 0, std::string(row.text(4))};
}

Event readEvent(const Query &row)
{
    const auto request = row.bytes(5);
    const auto scope = row.bytes(6);
    return {eventRef(row), {request.begin(), request.end()}, {scope.begin(), scope.end()}};
}

std::optional<Event> eventAt(const Database &db, RowId sequence)
{
    Query row(db, R"(SELECT seq,core_frontier,state,core_changed,token,request,effect
        FROM ops_pair_event WHERE seq=?1)", sequence);
    return row.next() ? std::optional(readEvent(row)) : std::nullopt;
}

std::optional<Event> eventFor(const Database &db, std::string_view id)
{
    Query row(db, R"(SELECT seq,core_frontier,state,core_changed,token,request,effect
        FROM ops_pair_event WHERE command_id=?1)", id);
    return row.next() ? std::optional(readEvent(row)) : std::nullopt;
}

void addEvent(const Database &db, const CatalogueCommit &commit, std::optional<std::string_view> id,
    std::optional<ByteView> request)
{
    const auto effect = encodeScope(commit.invalidation);
    const auto last = pragma(db, "SELECT COALESCE(max(seq),0) FROM ops_pair_event");
    if (last == std::numeric_limits<RowId>::max())
        fail(CoreErrorCode::Storage, "Pair sequence exhausted");
    write(db, R"(INSERT INTO ops_pair_event(seq,token,command_id,request,effect,core_frontier,core_changed)
        VALUES(?1,?2,?3,?4,?5,?6,?7))", last + 1, token(), id, request, ByteView(effect),
        static_cast<RowId>(commit.frontier), static_cast<RowId>(commit.changed));
}

struct Progress {
    RowId settled, quarantined;
    std::optional<std::string> firstQuarantine;
};

Progress progress(const Database &db, std::string_view historyOrigin)
{
    Query row(db, R"(SELECT settled,quarantined,first_quarantine,history_origin
        FROM ops_pair_progress WHERE singleton=1)");
    if (!row.next() || row.text(3) != historyOrigin) recovery("History is not the bound partner");
    return {row.integer(0), row.integer(1), row.null(2) ? std::nullopt : std::optional(std::string(row.text(2)))};
}

RowId lastEvent(const Database &db)
{
    return pragma(db, "SELECT COALESCE(max(seq),0) FROM ops_pair_event");
}

RowId lastReceipt(const Database &db)
{
    return pragma(db, "SELECT COALESCE(max(seq),0) FROM ops_pair_receipt");
}

struct Receipt {
    RowId historyFrontier;
    bool changed;
    std::optional<std::string> diagnostic;
};

Receipt receiptFor(const Database &db, const EventRef &event)
{
    Query row(db, R"(SELECT token,core_frontier,history_frontier,history_changed,diagnostic
        FROM ops_pair_receipt WHERE seq=?1)", event.seq);
    if (!row.next() || row.text(0) != event.token || row.integer(1) != event.coreFrontier
        || (event.state != 0 && (event.state == 2) != !row.null(4)))
        recovery("History receipt does not match Core event");
    if (row.integer(2) < 0 || static_cast<std::uint64_t>(row.integer(2)) > historyFrontier(db))
        recovery("History receipt exceeds its acknowledged write witness frontier");
    return {row.integer(2), row.integer(3) != 0, row.null(4) ? std::nullopt : std::optional(std::string(row.text(4)))};
}

// The last settled event and every event whose receipt is still to be settled.
std::vector<EventRef> watermarkEvents(const Database &core, RowId admitted, RowId settled, RowId applied)
{
    if (applied < settled || applied > admitted || applied - settled > maxSettlementBatch)
        recovery("Core and History operational watermarks disagree");
    std::vector<EventRef> tips;
    for (auto sequence = std::max<RowId>(settled, 1); sequence <= applied; ++sequence) {
        Query row(core, R"(SELECT seq,core_frontier,state,core_changed,token
            FROM ops_pair_event WHERE seq=?1)", sequence);
        if (!row.next() || ((sequence <= settled) != (row.integer(2) != 0)))
            recovery("Core event is missing or out of order");
        tips.push_back(eventRef(row));
    }
    return tips;
}

void requireRecording(const Database &core, std::string_view id)
{
    checkIdentity(id, "recording");
    if (!Query(core, R"(SELECT 1 FROM identity i JOIN entity e USING(rid)
        WHERE i.public_id=?1 AND e.kind='recording')", id).next())
        fail(CoreErrorCode::Unheld, "Observation requires a held Core recording");
}

HistoryCommit admitObservation(const Database &db, const MixedObservation &body, const Stop &stop)
{
    std::vector<HistoryRecord> records;
    records.reserve(body.history.size());
    for (const auto &item : body.history) records.push_back({item.kind, item.body});
    auto outcome = admitHistory(db, {body.catalogue.carrier, records, body.catalogue.profile}, stop);
    bool observesRecording = false;
    for (const auto &item : records) {
        if (item.kind != Listen) continue;
        const auto value = decodeRecord(item.body, decodeBudget);
        const auto lineage = textMember(value, "history");
        if (!Query(db, R"(SELECT 1 FROM history_identity i JOIN history_lineage l USING(rid)
            WHERE i.public_id=?1)", lineage).next())
            fail(CoreErrorCode::Unheld, "Observation requires a held History lineage");
        observesRecording |= textMember(value, "recording") == body.requiredRecording;
    }
    if (!observesRecording)
        fail(CoreErrorCode::Rejected, "Observation requires a listen of its Core recording");
    return outcome;
}

bool permanent(const CoreError &error)
{
    switch (error.code) {
    case CoreErrorCode::Unheld:
    case CoreErrorCode::Rejected:
    case CoreErrorCode::WrongOwner:
    case CoreErrorCode::Unrouted:
    case CoreErrorCode::ResourceRefused:
        return true;
    default:
        return false;
    }
}

void dirtySubject(const Database &db, RowId seq, std::string_view id)
{
    constexpr auto dirty = "INSERT OR IGNORE INTO ops_dirty_listen ";
    if (prefix(id) == "listen") {
        write(db, std::string(dirty) + R"(SELECT ?1,l.public_id FROM history_identity i
            CROSS JOIN history_listen l ON i.rid=l.rid WHERE i.public_id=?2)", seq, id);
    } else if (prefix(id) == "history") {
        write(db, std::string(dirty) + R"(SELECT ?1,l.public_id FROM history_identity i
            CROSS JOIN history_listen l ON i.rid=l.history_rid WHERE i.public_id=?2)", seq, id);
    } else if (prefix(id) == "listener") {
        write(db, std::string(dirty) + R"(SELECT ?1,l.public_id FROM history_lineage h
            CROSS JOIN history_listen l ON l.history_rid=h.rid WHERE h.listener_id=?2)", seq, id);
    } else if (prefix(id) == "link" || prefix(id) == "annotation" || prefix(id) == "evidence") {
        // Resolve a provenance attachment through its History-owned subject.
        Query subjects(db, R"(WITH RECURSIVE owner(rid) AS (
            SELECT rid FROM history_identity WHERE public_id=?1
            UNION SELECT e.subject_rid FROM owner o JOIN history_evidence e ON e.rid=o.rid
        )
        SELECT i.public_id FROM owner o JOIN history_identity i USING(rid)
            WHERE i.required_kind IN ('listen','history')
        UNION
        SELECT CASE WHEN k.kind='link' THEN k.first ELSE k.second END
            FROM owner o JOIN history_revision r USING(rid) JOIN history_assertion_key k USING(k)
        UNION
        SELECT k.third FROM owner o JOIN history_revision r USING(rid) JOIN history_assertion_key k USING(k)
            WHERE k.kind='link' AND k.second='same-listen')", id);
        while (subjects.next()) dirtySubject(db, seq, subjects.text(0));
    } else {
        for (const auto field : {"recording", "file", "listing", "connection"}) {
            if (prefix(id) != field) continue;
            write(db, std::string(dirty) + "SELECT ?1,public_id FROM history_listen WHERE "
                + field + "_id=?2", seq, id);
            break;
        }
        if (prefix(id) == "recording")
            write(db, std::string(dirty) + R"(SELECT ?1,l.public_id FROM history_assertion_key k
                CROSS JOIN history_identity i ON i.public_id=k.first
                CROSS JOIN history_listen l ON l.rid=i.rid
                WHERE k.kind='link' AND k.second='listen-of' AND k.third=?2)", seq, id);
    }
}

std::set<std::string> annotationEdits(const Database &core, const CoreInvalidation &scope)
{
    std::set<std::string> result;
    for (const auto &key : scope.annotations) {
        Query rows(core, R"(SELECT DISTINCT e.public_id FROM identity l CROSS JOIN identity s
            CROSS JOIN annotation_key k ON k.listener_rid=l.rid AND k.subject_rid=s.rid AND k.kind=?3
            JOIN annotation a USING(k) JOIN identity e ON e.rid=a.edit_rid
            WHERE l.public_id=?1 AND s.public_id=?2)", key.listener, key.subject, key.kind);
        while (rows.next()) result.emplace(rows.text(0));
    }
    return result;
}

void markDirty(const Database &db, const Event &event, const MixedObservation *body,
    const CoreInvalidation &scope, const std::set<std::string> &edits)
{
    for (const auto &edit : edits)
        write(db, R"(INSERT OR IGNORE INTO history_count_dirty
            SELECT k.second FROM history_count_edit e JOIN history_revision v USING(rid)
            JOIN history_assertion_key k USING(k) WHERE e.edit=?1 AND k.third='excluded/1')", edit);
    for (const auto &link : scope.links) {
        dirtySubject(db, event.ref.seq, link.from);
        if (const auto *entity = std::get_if<EntityTarget>(&link.to)) dirtySubject(db, event.ref.seq, entity->id);
    }
    for (const auto &annotation : scope.annotations) dirtySubject(db, event.ref.seq, annotation.subject);
    for (const auto &alias : scope.aliases) dirtySubject(db, event.ref.seq, alias.id);
    for (const auto &id : scope.holdings) dirtySubject(db, event.ref.seq, id);
    if (scope.trust) {
        Query provenance(db, "SELECT subject FROM ops_history_provenance WHERE origin=?1", scope.trust->origin);
        while (provenance.next()) dirtySubject(db, event.ref.seq, provenance.text(0));
        write(db, R"(INSERT OR IGNORE INTO history_count_dirty
            SELECT k.second FROM history_count_edit_origin o
            JOIN history_count_edit e ON e.edit=o.edit
            JOIN history_revision v ON v.rid=e.rid
            JOIN history_assertion_key k USING(k)
            WHERE o.origin=?1 AND k.kind='annotation' AND k.third='excluded/1')", scope.trust->origin);
    }
    if (body) {
        for (const auto &item : body->history)
            if (item.kind == Listen)
                dirtySubject(db, event.ref.seq, textMember(decodeRecord(item.body, decodeBudget), "id"));
    }
}

Receipt apply(HistoryStore &history, const Event &event, const std::optional<MixedObservation> &body,
    std::optional<std::string> diagnostic, const CoreInvalidation &scope, const std::set<std::string> &edits)
{
    const auto &db = PairProtocol::sql(history);
    const auto applied = lastReceipt(db);
    if (applied == event.ref.seq) {
        auto receipt = receiptFor(db, event.ref);
        PairProtocol::publish(history);
        return receipt;
    }
    if (applied != event.ref.seq - 1) recovery("History receipt order is broken");

    const auto commit = [&](bool accept) {
        Transaction tx(db);
        auto result = accept ? admitObservation(db, *body, Stop{}) : HistoryCommit{historyFrontier(db), false};
        write(db, R"(INSERT INTO ops_pair_receipt VALUES(?1,?2,?3,?4,?5,?6))",
            event.ref.seq, event.ref.token, event.ref.coreFrontier, static_cast<RowId>(result.frontier),
            static_cast<RowId>(result.changed), diagnostic);
        markDirty(db, event, accept ? &*body : nullptr, scope, edits);
        recordStamp(db);
        tx.commit();
        return Receipt{static_cast<RowId>(result.frontier), result.changed, diagnostic};
    };

    auto outcome = storeResult([&] { return commit(body && !diagnostic); });
    if (!outcome && body && !diagnostic && permanent(outcome.error())) {
        diagnostic = outcome.error().detail.substr(0, maxDiagnostic);
        outcome = storeResult([&] { return commit(false); });
    }
    if (!outcome) throw Failure{std::move(outcome.error())};
    PairProtocol::publish(history);
    return std::move(*outcome);
}

struct Invalidation {
    Event event;
    CoreInvalidation scope;
    std::set<std::string> edits;
};

// Consecutive pending events that carry no History facts of their own.
std::vector<Invalidation> pendingInvalidations(const Database &core, RowId settled, RowId limit)
{
    std::vector<Invalidation> result;
    Query rows(core, R"(SELECT seq,core_frontier,state,core_changed,token,request,effect
        FROM ops_pair_event WHERE seq>?1 ORDER BY seq LIMIT ?2)", settled, limit);
    std::size_t bytes = 0;
    while (bytes < maxSettlementBytes && rows.next() && rows.null(5)) {
        auto event = readEvent(rows);
        bytes += event.effect.size();
        if (event.ref.seq != ++settled || event.ref.state != 0) recovery("Core pending event is missing");
        auto scope = decodeScope(event.effect);
        auto edits = annotationEdits(core, scope);
        result.push_back({std::move(event), std::move(scope), std::move(edits)});
    }
    return result;
}

std::vector<Receipt> applyInvalidations(HistoryStore &history, const std::vector<Invalidation> &batch)
{
    const auto &db = PairProtocol::sql(history);
    const auto applied = lastReceipt(db);
    if (applied < batch.front().event.ref.seq - 1 || applied > batch.back().event.ref.seq)
        recovery("History receipt order is broken");
    std::vector<Receipt> receipts;
    receipts.reserve(batch.size());
    Transaction tx(db);
    const auto frontier = static_cast<RowId>(historyFrontier(db));
    for (const auto &[event, scope, edits] : batch) {
        if (event.ref.seq <= applied) {
            receipts.push_back(receiptFor(db, event.ref));
            continue;
        }
        write(db, "INSERT INTO ops_pair_receipt VALUES(?1,?2,?3,?4,0,NULL)",
            event.ref.seq, event.ref.token, event.ref.coreFrontier, frontier);
        markDirty(db, event, nullptr, scope, edits);
        recordStamp(db);
        receipts.push_back({frontier, false, std::nullopt});
    }
    if (applied != batch.back().event.ref.seq) tx.commit();
    PairProtocol::publish(history);
    return receipts;
}

void settleEvent(const Database &core, const EventRef &event, const Receipt &receipt)
{
    write(core, "UPDATE ops_pair_event SET state=?2 WHERE seq=?1 AND state=0",
        event.seq, receipt.diagnostic ? RowId(2) : RowId(1));
    if (sqlite3_changes(core.get()) != 1) recovery("Core event cannot be settled");
    write(core, R"(UPDATE ops_pair_progress SET settled=?1,
        quarantined=quarantined+(?2 IS NOT NULL), first_quarantine=COALESCE(first_quarantine,?2)
        WHERE singleton=1 AND settled=?1-1)", event.seq, receipt.diagnostic);
    if (sqlite3_changes(core.get()) != 1) recovery("Core event order is broken");
    recordStamp(core);
}

void settle(const Database &core, const EventRef &event, const Receipt &receipt)
{
    Transaction tx(core);
    settleEvent(core, event, receipt);
    tx.commit();
}

void settle(const Database &core, const std::vector<Invalidation> &batch, const std::vector<Receipt> &receipts)
{
    Transaction tx(core);
    for (std::size_t i = 0; i < batch.size(); ++i) settleEvent(core, batch[i].event.ref, receipts[i]);
    tx.commit();
}

CrossStoreOutcome outcome(const EventRef &event, const Receipt &receipt, bool replayed)
{
    return {static_cast<std::uint64_t>(event.seq), static_cast<std::uint64_t>(event.coreFrontier),
        static_cast<std::uint64_t>(receipt.historyFrontier), event.coreChanged, receipt.changed,
        replayed, receipt.diagnostic};
}

std::string stampToken(const Database &db, RowId serial)
{
    if (serial == 0) return "baseline";
    Query row(db, "SELECT token FROM ops_stamp WHERE serial=?1", serial);
    if (!row.next()) recovery("Store predates its acknowledged write witness");
    return std::string(row.text(0));
}

RowId witnessSerial(std::string_view field)
{
    RowId serial = -1;
    const auto end = field.data() + field.size();
    const auto parsed = std::from_chars(field.data(), end, serial);
    if (parsed.ec != std::errc{} || parsed.ptr != end || serial < 0)
        recovery("Invalid acknowledged write witness serial");
    return serial;
}

struct WitnessState {
    WriteWitness own;
    RowId last;
    std::optional<WriteWitness> peer;
    bool present;
};

WitnessState readWitness(const Database &db, std::string_view origin, bool allowAhead = false)
{
    const std::filesystem::path database(sqlite3_db_filename(db.get(), "main"));
    const auto path = database.native() + ".accepted";
    const auto last = pragma(db, "SELECT COALESCE(max(serial),0) FROM ops_stamp");
    const bool present = privateFileExists(path);
    WitnessState state{{std::string(origin), 0, "baseline"}, last, {}, present};
    if (!state.present) {
        if (last != 0) recovery("Missing acknowledged write witness");
        return state;
    }

    const auto rawRes = native::readFileText(path, maxWitnessBytes);
    if (!rawRes) {
        if (rawRes.error().find("exceeds limit") != std::string::npos) {
            recovery("Oversized acknowledged write witness");
        }
        recovery("Cannot read acknowledged write witness");
    }
    const auto fields = native::split(*rawRes, '\n', true);
    if ((fields.size() != 4 && fields.size() != 5) || fields.front() != origin
        || !fields.back().empty())
        recovery("Invalid acknowledged write witness");
    state.own.serial = witnessSerial(fields[1]);
    state.own.token = std::string(fields[2]);
    if ((!allowAhead && state.own.serial > last)
        || (state.own.serial <= last && state.own.token != stampToken(db, state.own.serial)))
        recovery("Store differs from its acknowledged write witness");
    if (fields.size() == 5) {
        const auto pin = native::split(fields[3], ' ', true);
        if (pin.size() != 3 || pin[0].empty() || pin[2].empty())
            recovery("Invalid acknowledged write witness peer pin");
        state.peer = WriteWitness{std::string(pin[0]), witnessSerial(pin[1]), std::string(pin[2])};
    }
    return state;
}

void checkPeer(const WitnessState &state, const Database &peer, const WitnessState &companion)
{
    const auto &pin = state.peer;
    if (pin && (pin->origin != companion.own.origin || pin->serial > companion.last
        || pin->token != stampToken(peer, pin->serial)))
        recovery("Companion store differs from its acknowledged write witness");
}

WriteWitness latestWitness(const Database &db, const WitnessState &state)
{
    return {state.own.origin, state.last, stampToken(db, state.last)};
}

bool advanceWitness(const Database &db, const WitnessState &state, const std::optional<WriteWitness> &peer)
{
    if (peer && state.peer && (peer->origin != state.peer->origin
        || (peer->serial == state.peer->serial && peer->token != state.peer->token)))
        recovery("Companion store differs from its acknowledged write witness");
    const bool advancePeer = peer && (!state.peer || peer->serial > state.peer->serial);
    if (state.present && state.own.serial == state.last && !advancePeer) return false;

    const std::filesystem::path database(sqlite3_db_filename(db.get(), "main"));
    const auto finalLeaf = database.filename().native() + ".accepted";
    const auto tempLeaf = finalLeaf + ".tmp";
    const auto own = latestWitness(db, state);
    std::string raw = own.origin + '\n' + std::to_string(own.serial) + '\n' + own.token + '\n';
    if (const auto &pin = advancePeer ? peer : state.peer)
        raw += pin->origin + ' ' + std::to_string(pin->serial) + ' ' + pin->token + '\n';
    const int directory = ::open(database.parent_path().c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (directory < 0) fail(CoreErrorCode::Storage, "Cannot open write witness directory");
    struct DirGuard {
        int fd;
        ~DirGuard() { if (fd >= 0) ::close(fd); }
    } dirGuard{directory};

    struct stat existingTemp{};
    if (::fstatat(directory, tempLeaf.c_str(), &existingTemp, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(existingTemp.st_mode) || existingTemp.st_uid != ::geteuid()
            || existingTemp.st_nlink != 1 || (existingTemp.st_mode & 07777) != 0600)
            fail(CoreErrorCode::UnsafePath, "Unsafe acknowledged write witness staging file");
        if (::unlinkat(directory, tempLeaf.c_str(), 0) != 0 && errno != ENOENT)
            fail(CoreErrorCode::Storage, "Cannot clear stale acknowledged write witness staging file");
    } else if (errno != ENOENT) {
        fail(CoreErrorCode::Storage, "Cannot inspect acknowledged write witness staging file");
    }

    const int fd = ::openat(directory, tempLeaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) fail(CoreErrorCode::Storage, "Cannot create acknowledged write witness staging file");
    bool published = false;
    struct FileGuard {
        int dirFd;
        int fileFd;
        const std::string &tempName;
        const bool &done;
        ~FileGuard() {
            if (fileFd >= 0) ::close(fileFd);
            if (!done) (void)::unlinkat(dirFd, tempName.c_str(), 0);
        }
    } fileGuard{directory, fd, tempLeaf, published};

    if (::fchmod(fd, 0600) != 0)
        fail(CoreErrorCode::Storage, "Cannot set acknowledged write witness permissions");
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto written = ::write(fd, raw.data() + offset, raw.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) fail(CoreErrorCode::Storage, "Cannot write acknowledged write witness");
        offset += static_cast<std::size_t>(written);
    }
    if (::fsync(fd) != 0)
        fail(CoreErrorCode::Storage, "Cannot sync acknowledged write witness");
    ::close(fileGuard.fileFd);
    fileGuard.fileFd = -1;
    if (::renameat(directory, tempLeaf.c_str(), directory, finalLeaf.c_str()) != 0)
        fail(CoreErrorCode::Storage, "Cannot publish acknowledged write witness");
    published = true;
    if (::fsync(directory) != 0)
        fail(CoreErrorCode::Storage, "Cannot sync write witness directory");
    return true;
}

void baseline(const Database &db, const WitnessState &state, const WriteWitness &peer)
{
    if (state.last) return;
    advanceWitness(db, state, peer);
    Transaction tx(db);
    recordStamp(db);
    tx.commit();
}

// A reader that opened during an import can keep a store in rollback mode. The
// store stays correct there, but its readers and writer then block each other.
bool usesWal(const Database &db)
{
    Query mode(db, "PRAGMA journal_mode");
    return mode.next() && mode.text(0) == "wal";
}

void resumeWal(const Database &db)
{
    if (usesWal(db)) return;
    db.check(sqlite3_busy_timeout(db.get(), 0));
    const auto resumed = storeResult([&] { db.configureWal(true); });
    db.check(sqlite3_busy_timeout(db.get(), 1500));
    if (!resumed && resumed.error().code != CoreErrorCode::Busy) throw Failure{resumed.error()};
}

std::vector<EventRef> checkedWatermarks(const Database &core, RowId settled, RowId admitted, RowId applied)
{
    auto tips = watermarkEvents(core, admitted, settled, applied);
    if (!tips.empty()) {
        const auto frontier = readInstallation(core).frontier;
        for (const auto &event : tips)
            if (event.coreFrontier < 0 || static_cast<std::uint64_t>(event.coreFrontier) > frontier)
                recovery("Core event exceeds its acknowledged write witness frontier");
    }
    return tips;
}

}

void recordStamp(const Database &db)
{
    write(db, "INSERT INTO ops_stamp(token) VALUES(?1)", token());
}

bool recordInvalidation(const Database &db, const CatalogueCommit &commit)
{
    const auto &scope = commit.invalidation;
    if (scope.links.empty() && scope.annotations.empty() && scope.aliases.empty()
        && scope.holdings.empty() && !scope.trust) return false;
    addEvent(db, commit, std::nullopt, std::nullopt);
    return true;
}

void checkWitness(const Database &db, std::string_view origin)
{
    readWitness(db, origin);
}

bool publishWitness(const Database &db, std::string_view origin, const std::optional<WriteWitness> &peer)
{
    return advanceWitness(db, readWitness(db, origin), peer);
}

std::optional<WriteWitness> PairProtocol::currentCoreWitness(const CoreStore &core)
{
    const auto &db = sql(core);
    const auto state = readWitness(db, readInstallation(db).writerOrigin, true);
    if (!state.present || state.own.serial != state.last) return {};
    return state.own;
}

void PairProtocol::start(CoreStore &core, const HistoryCall &history)
{
    StartupTiming::mark("pair_start");
    const auto &db = sql(core);
    const auto own = readWitness(db, readInstallation(db).writerOrigin);
    const bool bound = pragma(db, "SELECT count(*) FROM ops_pair_progress");
    const auto admitted = lastEvent(db);
    if (!bound && admitted != 0) recovery("Core pair identity is missing");

    WitnessState peer;
    RowId applied = 0;
    history([&](HistoryStore &store) {
        const auto &other = sql(store);
        peer = readWitness(other, checkedResult(store.installation()).writerOrigin);
        checkPeer(own, other, peer);
        applied = lastReceipt(other);
        StartupTiming::mark("pair_receipt_count_start");
        if (applied != pragma(other, "SELECT count(*) FROM ops_pair_receipt"))
            recovery("History receipt sequence has a hole");
        StartupTiming::mark("pair_receipt_count_done");
    });
    checkPeer(peer, db, own);
    const auto state = bound ? progress(db, peer.own.origin) : Progress{};
    StartupTiming::mark("pair_event_check_start");
    if (pragma(db, "PRAGMA user_version") >= pairEventIndexSchemaVersion) {
        const auto total = pragma(db, "SELECT count(*) FROM ops_pair_event");
        StartupTiming::mark("pair_event_count_done");
        if (total != admitted || state.settled > admitted)
            recovery("Core event sequence has a hole or a mismatched settlement");
        if (Query(db, "SELECT 1 FROM ops_pair_event WHERE state=0 AND seq<=?1 LIMIT 1", state.settled).next()
            || Query(db, "SELECT 1 FROM ops_pair_event WHERE state IN (1,2) AND seq>?1 LIMIT 1", state.settled).next()
            || pragma(db, "SELECT count(*) FROM ops_pair_event WHERE state=2") != state.quarantined) {
            recovery("Core event sequence has a hole or a mismatched settlement");
        }
    } else {
        Query ledger(db, R"(SELECT count(*),count(*) FILTER(WHERE seq<=?1 AND state!=0),
            count(*) FILTER(WHERE state!=0),count(*) FILTER(WHERE state=2) FROM ops_pair_event)", state.settled);
        if (!ledger.next() || ledger.integer(0) != admitted || ledger.integer(1) != state.settled
            || ledger.integer(2) != state.settled || ledger.integer(3) != state.quarantined)
            recovery("Core event sequence has a hole or a mismatched settlement");
    }
    StartupTiming::mark("pair_event_check_done");
    const auto tips = checkedWatermarks(db, state.settled, admitted, applied);
    history([&](HistoryStore &store) {
        const auto &other = sql(store);
        for (const auto &event : tips) receiptFor(other, event);
        baseline(other, peer, own.own);
    });
    if (!bound) {
        Transaction tx(db);
        write(db, "INSERT INTO ops_pair_progress(singleton,history_origin) VALUES(1,?1)", peer.own.origin);
        tx.commit();
    }
    baseline(db, own, peer.own);
    StartupTiming::mark("pair_baseline_done");
    recover(core, history);
}

void PairProtocol::flushWitnesses(CoreStore &core, const HistoryCall &history)
{
    const auto &db = sql(core);
    const auto own = readWitness(db, readInstallation(db).writerOrigin);
    WitnessState peer;
    std::optional<WriteWitness> peerPin;
    history([&](HistoryStore &store) {
        const auto &other = sql(store);
        peer = readWitness(other, checkedResult(store.installation()).writerOrigin);
        checkPeer(own, other, peer);
        peerPin = latestWitness(other, peer);
    });
    checkPeer(peer, db, own);
    // A current three-line pair does not acquire pins until a write.
    if (own.peer || peer.peer || coreWitnessAdvanced(core)
        || own.own.serial < own.last || peer.own.serial < peer.last) {
        if (peer.own.serial < peer.last || !peer.peer || peer.peer->serial < own.last) {
            const auto pin = latestWitness(db, own);
            history([&](HistoryStore &store) { publish(store, pin); });
        }
    } else {
        peerPin.reset();
    }
    advanceWitness(db, own, peerPin);
    clearCoreWitnessAdvanced(core);
}

void PairProtocol::recover(CoreStore &core, const HistoryCall &history, const Stop &cancelled, bool restoring)
{
    const auto &db = sql(core);
    resumeWal(db);
    const auto admitted = lastEvent(db);
    std::string historyOrigin;
    RowId applied = 0;
    history([&](HistoryStore &store) {
        resumeWal(sql(store));
        historyOrigin = checkedResult(store.installation()).writerOrigin;
        applied = lastReceipt(sql(store));
    });
    auto settled = progress(db, historyOrigin).settled;
    const auto tips = checkedWatermarks(db, settled, admitted, applied);
    if (!tips.empty())
        history([&](HistoryStore &store) {
            for (const auto &event : tips) receiptFor(sql(store), event);
        });
    // An interrupted restore can be discarded only while at most one receipt
    // is ahead of Core.
    const auto batchLimit = restoring ? RowId(1) : maxSettlementBatch;
    while (settled < admitted) {
        // Each commit and its witness flush the disk several times, so a scan
        // settles its captures together instead of one by one.
        if (const auto batch = pendingInvalidations(db, settled, batchLimit); !batch.empty()) {
            std::vector<Receipt> receipts;
            history([&](HistoryStore &store) { receipts = applyInvalidations(store, batch); });
            settle(db, batch, receipts);
            publish(core);
            settled = batch.back().event.ref.seq;
            continue;
        }
        const auto event = eventAt(db, ++settled);
        if (!event || event->ref.state != 0) recovery("Core pending event is missing");
        const auto body = event->request.empty() ? std::nullopt : std::optional(decodeObservation(event->request));
        std::optional<std::string> diagnostic;
        if (body) {
            const auto required = storeResult([&] { requireRecording(db, body->requiredRecording); });
            if (!required) {
                if (!permanent(required.error())) throw Failure{required.error()};
                diagnostic = required.error().detail.substr(0, maxDiagnostic);
            }
        }
        const auto scope = decodeScope(event->effect);
        const auto edits = annotationEdits(db, scope);
        Receipt receipt{};
        history([&](HistoryStore &store) { receipt = apply(store, *event, body, diagnostic, scope, edits); });
        settle(db, event->ref, receipt);
        publish(core);
    }
    flushWitnesses(core, history);
    if (!progress(db, historyOrigin).quarantined) {
        history([&](HistoryStore &store) { store.refreshCounts(static_cast<std::uint64_t>(admitted), cancelled); });
    }
}

bool PairProtocol::walPending(const CoreStore &core, const HistoryCall &history)
{
    bool pending = !usesWal(sql(core));
    history([&](HistoryStore &store) { pending |= !usesWal(sql(store)); });
    return pending;
}

CrossStoreOutcome PairProtocol::execute(CoreStore &core, const HistoryCall &history,
    const CrossStoreCommand &command, const std::function<bool()> &cancelled)
{
    const auto &db = sql(core);
    if (command.id.empty() || command.id.size() > 128)
        fail(CoreErrorCode::Rejected, "Invalid observation command ID");
    const auto request = encodeObservation(command.body);
    auto event = eventFor(db, command.id);
    const bool replayed = event.has_value();
    if (event && !std::ranges::equal(event->request, request))
        fail(CoreErrorCode::Rejected, "CROSS-COMMAND-ID-REUSED");
    recover(core, history);
    if (!event) {
        checkCancelled(cancelled);
        history([&](HistoryStore &store) {
            const auto &peer = sql(store);
            Transaction preview(peer);
            admitObservation(peer, command.body, cancelled);
        });
        Transaction tx(db);
        const auto &batch = command.body.catalogue;
        std::vector<CatalogueRecord> records;
        records.reserve(batch.records.size());
        for (const auto &item : batch.records) records.push_back({item.kind, item.body});
        const auto commit = acceptCatalogue(db, {{batch.carrier, batch.origin, batch.exportGeneration,
            batch.playlist, batch.profile}, records}, cancelled);
        requireRecording(db, command.body.requiredRecording);
        queueBindingChanges(db, commit.invalidation);
        addEvent(db, commit, command.id, ByteView(request));
        recordStamp(db);
        checkCancelled(cancelled);
        core.commitSources(tx, commit, cancelled);
        recover(core, history);
    }
    event = eventFor(db, command.id);
    if (!event || event->ref.state == 0) recovery("Observation has no settled receipt");
    Receipt receipt{};
    history([&](HistoryStore &store) { receipt = receiptFor(sql(store), event->ref); });
    publish(core);
    return outcome(event->ref, receipt, replayed);
}

PortableImportOutcome PairProtocol::importPortable(CoreStore &core, const HistoryCall &history,
    const PortableStage &stage, const PortableStop &stop, const OwnCheckpoint *choice)
{
    const auto &db = sql(core);
    if (const auto receipt = choice ? std::nullopt : portableReceipt(db, stage)) {
        recover(core, history, stop);
        if (!portableReceiptNeedsRepair(db, stage, stop))
            return *receipt;
        Transaction tx(db);
        CatalogueCommit catalogue{};
        catalogue.frontier = readInstallation(db).frontier;
        const auto repaired = repairPortableReceipt(db, stage, *receipt, catalogue, stop);
        recordStamp(db);
        checkCancelled(stop);
        core.commitSources(tx, catalogue, stop);
        recover(core, history, stop);
        return repaired;
    }

    checkCancelled(stop);
    recover(core, history, stop);
    const bool pairedCommit = portableHasHistory(stage);
    HistoryInstallation installation;
    std::string historyFile;
    history([&](HistoryStore &other) {
        installation = checkedResult(other.installation());
        if (pairedCommit) historyFile = sqlite3_db_filename(sql(other).get(), "main");
    });

    // SQLite's super-journal covers separate databases on one connection in
    // rollback mode. Writer queues are reserved through detach and WAL restore.
    // A pinned external read may defer the operation before any rows change.
    const auto rollbackMode = [](const Database &database, const char *setting) {
        Query mode(database, setting);
        if (!mode.next() || mode.text(0) != "delete")
            fail(CoreErrorCode::Busy, "A pinned snapshot is using the selected library");
    };
    std::optional<PortableReadBarrier> readers;
    if (pairedCommit) {
        const char *mainFile = sqlite3_db_filename(db.get(), "main");
        readers.emplace(mainFile ? std::string(mainFile) : std::string{});
    }
    bool historyRollback = false, coreRollback = false, attached = false;
    // Every step is tried. Recovery repeats a switch that a reader has blocked,
    // and any other failure is returned.
    const auto restore = [&] {
        std::optional<CoreError> failure;
        const auto runStep = [&](auto &&step) {
            const auto done = storeResult(step);
            if (!done && !failure) failure = done.error();
        };
        const auto runSwitch = [&](auto &&step) {
            const auto done = storeResult(step);
            if (!done && done.error().code != CoreErrorCode::Busy && !failure) failure = done.error();
        };
        if (attached) runStep([&] { db.exec("DETACH DATABASE imported_history"); });
        if (coreRollback) runSwitch([&] { db.configureWal(true); });
        if (historyRollback)
            runSwitch([&] { history([](HistoryStore &other) { sql(other).configureWal(true); }); });
        return failure;
    };
    PortableImportOutcome outcome;
    try {
        if (pairedCommit) {
            // An earlier import can have failed to detach.
            if (Query(db, "SELECT 1 FROM pragma_database_list WHERE name='imported_history'").next())
                db.exec("DETACH DATABASE imported_history");
            history([&](HistoryStore &other) {
                rollbackMode(sql(other), "PRAGMA journal_mode=DELETE");
            });
            historyRollback = true;
            rollbackMode(db, "PRAGMA journal_mode=DELETE");
            coreRollback = true;
            write(db, "ATTACH DATABASE ?1 AS imported_history", historyFile);
            attached = true;
            rollbackMode(db, "PRAGMA imported_history.journal_mode=DELETE");
            db.exec("PRAGMA imported_history.synchronous=FULL");
        }
        Transaction tx(db);
        CatalogueCommit catalogue{};
        outcome = admitPortable(db, stage, installation.writerOrigin, installation.frontier, attached, catalogue, stop, choice);
        recordStamp(db);
        if (outcome.historyFrontier != installation.frontier)
            write(db, "INSERT INTO imported_history.ops_stamp(token) VALUES(?1)", token());
        checkCancelled(stop);
        core.commitSources(tx, catalogue, stop);
    } catch (...) {
        (void)restore();
        throw;
    }
    if (const auto failure = restore()) throw Failure{*failure};
    // The import is durable. A reader that blocks settlement in rollback mode
    // leaves it to the next recovery, which needs both stores acknowledged as
    // they are now. A restored checkpoint has no later recovery.
    const auto settled = storeResult([&] { recover(core, history, {}, choice != nullptr); });
    if (!settled) {
        if (choice || settled.error().code != CoreErrorCode::Busy) throw Failure{settled.error()};
        flushWitnesses(core, history);
    }
    return outcome;
}

void PairProtocol::verifyWritable(const HistoryPath &path, const PortableStop &stop)
{
    checkCancelled(stop);
    const auto owner = GenerationLease::acquire(path.corePath(), false);
    const auto core = checkedResult(CoreStore::open(path.corePath(), CoreOpen::WriteExisting, owner, true, stop));
    const auto installation = checkedResult(core.installation());
    const auto history = checkedResult(HistoryStore::open(path, HistoryOpen::WriteExisting, owner, &installation));
    if (!cut(core, history).complete())
        fail(CoreErrorCode::RecoveryRequired, "Reopened legacy stores do not form a settled pair");
    const Transaction coreWrite(sql(core));
    const Transaction historyWrite(sql(history));
}

void PairProtocol::writeLegacyPair(const HistoryPath &path, const std::shared_ptr<GenerationLease> &owner,
    const std::function<void(const CoreInstallation &, const HistoryInstallation &)> &checkOwners,
    const std::function<CatalogueCommit(const Database &)> &change, const PortableStop &stop)
{
    checkCancelled(stop);
    auto core = checkedResult(CoreStore::open(path.corePath(), CoreOpen::WriteExisting, owner, true, stop));
    const auto installation = checkedResult(core.installation());
    auto history = checkedResult(HistoryStore::open(path, HistoryOpen::WriteExisting, owner, &installation));
    checkOwners(installation, checkedResult(history.installation()));
    const HistoryCall useHistory = [&](auto use) { use(history); };
    start(core, useHistory);
    if (!cut(core, history).complete()) recovery("Legacy records require a settled Core and History pair");

    const auto &db = sql(core);
    bool changed;
    {
        Transaction tx(db);
        const auto commit = change(db);
        changed = commit.changed;
        checkCancelled(stop);
        if (changed) {
            recordStamp(db);
            core.commitSources(tx, commit, stop);
        }
    }
    if (changed) recover(core, useHistory);
    if (!cut(core, history).complete()) recovery("Legacy records could not settle the paired cut");
    for (const auto *store : {&db, &sql(history)})
        store->check(sqlite3_wal_checkpoint_v2(store->get(), "main", SQLITE_CHECKPOINT_FULL, nullptr, nullptr));
}

std::size_t PairProtocol::enrichLegacyPlaylistMatches(const HistoryPath &path,
    const std::shared_ptr<GenerationLease> &owner,
    const std::function<void(const CoreInstallation &, const HistoryInstallation &)> &checkOwners,
    const std::function<std::size_t(const Database &)> &enrich, const PortableStop &stop)
{
    std::size_t added = 0;
    writeLegacyPair(path, owner, checkOwners, [&](const Database &db) {
        added = enrich(db);
        return CatalogueCommit{readInstallation(db).frontier, added != 0, {}, {}};
    }, stop);
    return added;
}

void PairProtocol::carryLegacyFiles(const HistoryPath &path, const std::vector<std::string> &enabledRoots,
    const PortableStop &stop)
{
    if (enabledRoots.empty()) return;
    writeLegacyPair(path, GenerationLease::acquire(path.corePath(), true), [](const auto &, const auto &) {},
        [&](const Database &db) {
            CatalogueCommit commit{readInstallation(db).frontier, false, {}, {}};
            const auto rows = detail::legacyFilesToCarry(db, enabledRoots, stop);
            for (std::size_t first = 0; first < rows.size(); first += CarryLegacyFiles::maxBatchSize) {
                const auto count = std::min(CarryLegacyFiles::maxBatchSize, rows.size() - first);
                const auto batch = std::span(rows).subspan(first, count);
                std::ranges::move(detail::carryLegacyFiles(db, {enabledRoots, {batch.begin(), batch.end()}}, stop),
                    std::back_inserter(commit.changedLocalFiles));
            }
            commit.changed = !commit.changedLocalFiles.empty();
            return commit;
        }, stop);
}

void PairProtocol::restoreFresh(const HistoryPath &path, const PortableStage &stage, const OwnCheckpoint &choice,
    const PortableStop &stop, std::shared_ptr<GenerationLease> *heldLease)
{
    restoreUsed(path, stage, choice, stop, {}, heldLease);
}

void PairProtocol::restoreUsed(const HistoryPath &path, const PortableStage &stage, const OwnCheckpoint &choice,
    const PortableStop &stop, const std::function<void()> &onStageCreated,
    std::shared_ptr<GenerationLease> *heldLease)
{
    initialize(path, stop, onStageCreated, heldLease, [&](CoreStore &core, const HistoryCall &history) {
        (void)importPortable(core, history, stage, stop, &choice);
    });
}

void PairProtocol::createEmpty(const HistoryPath &path, const std::function<void()> &onStageCreated,
    std::shared_ptr<GenerationLease> *heldLease)
{
    initialize(path, {}, onStageCreated, heldLease, [](CoreStore &core, const HistoryCall &history) {
        // Database gives a new library database the same two.
        for (const auto *alias : {"clássica", "classique"})
            (void)checkedResult(core.editGenreSettings(EditGenreAlias{alias, "classical"}, {}));
        flushWitnesses(core, history);
    });
}

void PairProtocol::initialize(const HistoryPath &path, const PortableStop &stop,
    const std::function<void()> &onStageCreated, std::shared_ptr<GenerationLease> *heldLease,
    const std::function<void(CoreStore &, const HistoryCall &)> &fill)
{
    auto owner = GenerationLease::acquire(path.corePath(), true);
    if (heldLease) *heldLease = owner;
    auto core = checkedResult(CoreStore::open(path.corePath(), CoreOpen::Initialize, owner, true, stop));
    if (onStageCreated) onStageCreated();
    const auto installation = checkedResult(core.installation());
    auto history = checkedResult(HistoryStore::open(path, HistoryOpen::InitializePair, owner, &installation));
    const HistoryCall useHistory = [&](auto use) { use(history); };
    start(core, useHistory);
    owner->publishReaders();
    fill(core, useHistory);
}

PairProtocol::CoreProgress PairProtocol::coreProgress(const CoreStore &core)
{
    const auto &coreDb = sql(core);
    const auto installation = readInstallation(coreDb);
    Query row(coreDb, R"(SELECT settled,quarantined,first_quarantine FROM ops_pair_progress WHERE singleton=1)");
    RowId settled = 0, quarantined = 0;
    std::optional<std::string> firstQuarantine;
    if (row.next()) {
        settled = row.integer(0);
        quarantined = row.integer(1);
        if (!row.null(2)) firstQuarantine = std::string(row.text(2));
    }
    return {installation.frontier, static_cast<std::uint64_t>(lastEvent(coreDb)),
        static_cast<std::uint64_t>(settled), static_cast<std::uint64_t>(quarantined),
        std::move(firstQuarantine)};
}

PairProtocol::HistoryProgress PairProtocol::historyProgress(const HistoryStore &history)
{
    const auto &historyDb = sql(history);
    const auto peer = checkedResult(history.installation());
    return {peer.frontier, static_cast<std::uint64_t>(lastReceipt(historyDb))};
}

PairedCut PairProtocol::cut(const CoreStore &core, const HistoryStore &history)
{
    // Reads verify the witnesses on the pinned copies as well. A file
    // replaced out of band can differ from the still-open writer inode.
    const auto &coreDb = sql(core);
    const auto &historyDb = sql(history);
    const auto installation = readInstallation(coreDb);
    const auto peer = checkedResult(history.installation());
    const auto own = readWitness(coreDb, installation.writerOrigin);
    const auto companion = readWitness(historyDb, peer.writerOrigin);
    if (!own.present || !companion.present || own.own.serial != own.last || companion.own.serial != companion.last)
        recovery("Paired cut exceeds its acknowledged write witness");
    checkPeer(own, historyDb, companion);
    checkPeer(companion, coreDb, own);
    const auto state = progress(coreDb, peer.writerOrigin);
    const auto admitted = lastEvent(coreDb);
    const auto applied = lastReceipt(historyDb);
    for (const auto &event : checkedWatermarks(coreDb, state.settled, admitted, applied))
        receiptFor(historyDb, event);
    return {installation.frontier, peer.frontier, static_cast<std::uint64_t>(admitted),
        static_cast<std::uint64_t>(state.settled), static_cast<std::uint64_t>(applied),
        static_cast<std::uint64_t>(state.quarantined), state.firstQuarantine};
}

CoreResult<std::vector<std::string>> PairProtocol::effects(const HistoryStore &history,
    std::uint64_t seq, std::string_view after, unsigned limit)
{
    return storeResult([&] {
        if (!seq || seq > static_cast<std::uint64_t>(std::numeric_limits<RowId>::max()) || !limit || limit > 1000)
            fail(CoreErrorCode::Rejected, "Invalid History invalidation page");
        Query rows(sql(history), R"(SELECT listen_id FROM ops_dirty_listen WHERE seq=?1 AND listen_id>?2
            ORDER BY listen_id LIMIT ?3)", static_cast<RowId>(seq), after, static_cast<RowId>(limit));
        std::vector<std::string> result;
        while (rows.next()) result.emplace_back(rows.text(0));
        return result;
    });
}

CoreResult<std::optional<PairOperation>> PairProtocol::operation(const CoreStore &core,
    const HistoryStore &history, std::uint64_t sequence)
{
    return storeResult([&]() -> std::optional<PairOperation> {
        if (!sequence || sequence > static_cast<std::uint64_t>(std::numeric_limits<RowId>::max()))
            fail(CoreErrorCode::Rejected, "Invalid pair operation sequence");
        Query row(sql(core), R"(SELECT seq,core_frontier,state,core_changed,token,command_id,effect
            FROM ops_pair_event WHERE seq=?1)", static_cast<RowId>(sequence));
        if (!row.next()) return std::nullopt;
        const auto event = eventRef(row);
        PairOperation result{row.null(5) ? std::nullopt : std::optional(std::string(row.text(5))),
            static_cast<PairDisposition>(event.state), static_cast<std::uint64_t>(event.coreFrontier),
            std::nullopt, std::nullopt, decodeScope(row.bytes(6))};
        if (event.seq <= lastReceipt(sql(history))) {
            const auto receipt = receiptFor(sql(history), event);
            result.historyFrontier = static_cast<std::uint64_t>(receipt.historyFrontier);
            result.diagnostic = receipt.diagnostic;
        }
        return result;
    });
}

}
