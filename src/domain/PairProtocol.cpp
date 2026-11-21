#include "domain/PairProtocol.h"
#include "domain/binding/BindingWriter.h"

#include "domain/CoreGraph.h"
#include "domain/HistoryRecords.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QFile>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <set>
#include <unistd.h>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

constexpr auto decodeBudget = 4 * CatalogueBatch::maxBytes;
constexpr std::size_t maxDiagnostic = 240;

[[noreturn]] void recovery(std::string message)
{
    fail(CoreErrorCode::RecoveryRequired, std::move(message));
}

std::string token()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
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
    return {row.integer(2), row.integer(3) != 0, row.null(4) ? std::nullopt : std::optional(std::string(row.text(4)))};
}

std::vector<EventRef> watermarkEvents(const Database &core, RowId admitted, RowId settled, RowId applied)
{
    if (applied < settled || applied > admitted || applied - settled > 1)
        recovery("Core and History operational watermarks disagree");
    std::vector<EventRef> tips;
    for (const auto sequence : {settled, applied > settled ? applied : RowId(0)}) {
        if (!sequence) continue;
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
    auto result = checkedResult(std::move(outcome));
    PairProtocol::publish(history);
    return result;
}

void settle(const Database &core, const EventRef &event, const Receipt &receipt)
{
    Transaction tx(core);
    write(core, "UPDATE ops_pair_event SET state=?2 WHERE seq=?1 AND state=0",
        event.seq, receipt.diagnostic ? RowId(2) : RowId(1));
    if (sqlite3_changes(core.get()) != 1) recovery("Core event cannot be settled");
    write(core, R"(UPDATE ops_pair_progress SET settled=?1,
        quarantined=quarantined+(?2 IS NOT NULL), first_quarantine=COALESCE(first_quarantine,?2)
        WHERE singleton=1 AND settled=?1-1)", event.seq, receipt.diagnostic);
    if (sqlite3_changes(core.get()) != 1) recovery("Core event order is broken");
    recordStamp(core);
    tx.commit();
}

CrossStoreOutcome outcome(const EventRef &event, const Receipt &receipt, bool replayed)
{
    return {static_cast<std::uint64_t>(event.seq), static_cast<std::uint64_t>(event.coreFrontier),
        static_cast<std::uint64_t>(receipt.historyFrontier), event.coreChanged, receipt.changed,
        replayed, receipt.diagnostic};
}

struct Stamp {
    RowId serial;
    std::string token;
};

Stamp readStamp(const Database &db, RowId serial)
{
    if (serial == 0) return {0, "baseline"};
    Query row(db, "SELECT token FROM ops_stamp WHERE serial=?1", serial);
    if (!row.next()) recovery("Store predates its acknowledged write witness");
    return {serial, std::string(row.text(0))};
}

void baseline(const Database &db, std::string_view origin)
{
    if (pragma(db, "SELECT EXISTS(SELECT 1 FROM ops_stamp)")) return;
    checkWitness(db, origin, true);
    Transaction tx(db);
    recordStamp(db);
    tx.commit();
    checkWitness(db, origin, true);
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

void checkWitness(const Database &db, std::string_view origin, bool advance)
{
    const std::filesystem::path database(sqlite3_db_filename(db.get(), "main"));
    const auto path = database.native() + ".accepted";
    const auto last = pragma(db, "SELECT COALESCE(max(serial),0) FROM ops_stamp");
    const auto originBytes = QByteArray::fromStdString(std::string(origin));
    if (privateFileExists(path)) {
        QFile file(QFile::decodeName(path.c_str()));
        if (!file.open(QIODevice::ReadOnly)) recovery("Cannot read acknowledged write witness");
        const auto raw = file.read(256);
        if (!file.atEnd()) recovery("Oversized acknowledged write witness");
        const auto fields = raw.split('\n');
        RowId serial = -1;
        if (fields.size() != 4 || fields[0] != originBytes || !fields[3].isEmpty())
            recovery("Invalid acknowledged write witness");
        const auto parsed = std::from_chars(fields[1].constData(), fields[1].constData() + fields[1].size(), serial);
        if (parsed.ec != std::errc{} || parsed.ptr != fields[1].constData() + fields[1].size()
            || serial < 0 || serial > last || fields[2] != QByteArray::fromStdString(readStamp(db, serial).token))
            recovery("Store differs from its acknowledged write witness");
        if (!advance || serial == last) return;
    } else if (last != 0) {
        recovery("Missing acknowledged write witness");
    }
    if (!advance) return;
    const auto stamp = readStamp(db, last);
    const auto raw = originBytes + '\n' + QByteArray::number(stamp.serial) + '\n'
        + QByteArray::fromStdString(stamp.token) + '\n';
    QSaveFile file(QFile::decodeName(path.c_str()));
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || file.write(raw) != raw.size() || !file.flush() || ::fsync(file.handle()) != 0 || !file.commit())
        fail(CoreErrorCode::Storage, "Cannot publish acknowledged write witness");
    const int directory = ::open(database.parent_path().c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    if (directory < 0) fail(CoreErrorCode::Storage, "Cannot open write witness directory");
    const int synced = ::fsync(directory);
    ::close(directory);
    if (synced != 0) fail(CoreErrorCode::Storage, "Cannot sync write witness directory");
}

void PairProtocol::start(CoreStore &core, const HistoryCall &history)
{
    witness(core, false);
    HistoryInstallation peer;
    history([&](HistoryStore &store) {
        witness(store, false);
        if (lastReceipt(sql(store)) != pragma(sql(store), "SELECT count(*) FROM ops_pair_receipt"))
            recovery("History receipt sequence has a hole");
        peer = checkedResult(store.installation());
    });
    const auto &db = sql(core);
    if (!pragma(db, "SELECT count(*) FROM ops_pair_progress")) {
        if (lastEvent(db) != 0) recovery("Core pair identity is missing");
        Transaction tx(db);
        write(db, "INSERT INTO ops_pair_progress(singleton,history_origin) VALUES(1,?1)", peer.writerOrigin);
        tx.commit();
    }
    {
        const auto state = progress(db, peer.writerOrigin);
        Query ledger(db, R"(SELECT count(*),count(*) FILTER(WHERE seq<=?1 AND state!=0),
            count(*) FILTER(WHERE state!=0),count(*) FILTER(WHERE state=2) FROM ops_pair_event)", state.settled);
        if (!ledger.next() || ledger.integer(0) != lastEvent(db) || ledger.integer(1) != state.settled
            || ledger.integer(2) != state.settled || ledger.integer(3) != state.quarantined)
            recovery("Core event sequence has a hole or a mismatched settlement");
    }
    // Establish baseline witnesses before the first write can be admitted.
    baseline(db, readInstallation(db).writerOrigin);
    history([&](HistoryStore &store) { baseline(sql(store), peer.writerOrigin); });
    recover(core, history);
    publish(core);
    history([](HistoryStore &store) { publish(store); });
}

void PairProtocol::recover(CoreStore &core, const HistoryCall &history, const Stop &cancelled)
{
    const auto &db = sql(core);
    const auto admitted = lastEvent(db);
    std::string historyOrigin;
    RowId applied = 0;
    history([&](HistoryStore &store) {
        historyOrigin = checkedResult(store.installation()).writerOrigin;
        applied = lastReceipt(sql(store));
    });
    auto settled = progress(db, historyOrigin).settled;
    const auto tips = watermarkEvents(db, admitted, settled, applied);
    if (!tips.empty())
        history([&](HistoryStore &store) {
            for (const auto &event : tips) receiptFor(sql(store), event);
        });
    while (settled < admitted) {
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
    if (!progress(db, historyOrigin).quarantined) {
        history([&](HistoryStore &store) { store.refreshCounts(static_cast<std::uint64_t>(admitted), cancelled); });
    }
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

PairedCut PairProtocol::cut(const CoreStore &core, const HistoryStore &history)
{
    // Reads verify the witnesses on the pinned copies as well. A file
    // replaced out of band can differ from the still-open writer inode.
    witness(core, false);
    witness(history, false);
    const auto &coreDb = sql(core);
    const auto &historyDb = sql(history);
    const auto peer = checkedResult(history.installation());
    const auto state = progress(coreDb, peer.writerOrigin);
    const auto admitted = lastEvent(coreDb);
    const auto applied = lastReceipt(historyDb);
    for (const auto &event : watermarkEvents(coreDb, admitted, state.settled, applied))
        receiptFor(historyDb, event);
    return {readInstallation(coreDb).frontier, peer.frontier, static_cast<std::uint64_t>(admitted),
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
