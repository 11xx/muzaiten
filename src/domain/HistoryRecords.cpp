#include "domain/HistoryRecords.h"

#include "domain/CoreGraph.h"
#include "musicdata/ClaimGraph.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/RecordReferences.h"

#include <algorithm>
#include <map>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

bool historySubject(std::string_view kind)
{
    return oneOf(kind, "history|listen");
}

bool assertionSubject(std::string_view kind)
{
    return oneOf(kind, "link|annotation|evidence");
}

Holding holding(const Query &row)
{
    const auto bytes = row.bytes(2);
    return {std::string(row.text(0)), std::string(row.text(1)), {bytes.begin(), bytes.end()}, std::nullopt};
}

RowId intern(const Database &sql, std::string_view id)
{
    write(sql, R"(INSERT INTO history_identity(public_id,required_kind) VALUES(?1,?2)
        ON CONFLICT(public_id) DO NOTHING)", id, prefix(id));
    Query row(sql, "SELECT rid FROM history_identity WHERE public_id=?1", id);
    if (!row.next()) fail(CoreErrorCode::Storage, "Missing History identity");
    return row.integer(0);
}

Bytes orderKey(const std::optional<ViewTime> &utc)
{
    if (!utc) return {2};
    Bytes key{static_cast<std::uint8_t>(utc->nonnegative)};
    for (int shift = 56; shift >= 0; shift -= 8)
        key.push_back(static_cast<std::uint8_t>(utc->order >> shift));
    return key;
}

std::optional<ViewTime> orderTime(ByteView bytes)
{
    if (bytes.size() == 1 && bytes.front() == 2) return std::nullopt;
    if (bytes.size() != 9 || bytes.front() > 1)
        fail(CoreErrorCode::Storage, "Invalid History time index");
    std::uint64_t order = 0;
    for (const auto byte : bytes.subspan(1))
        order = (order << 8) | byte;
    return ViewTime{bytes.front() != 0, order};
}

std::optional<std::string_view> reference(const Value *body, std::string_view field)
{
    if (const auto *id = get<std::string>(member(body, field))) return *id;
    return std::nullopt;
}

void indexLineage(const Database &sql, RowId row, const Value &body)
{
    const auto kind = textMember(body, "kind");
    for (const std::string_view witness : {"native-player", "manual", "provider-row", "receipt", "bridge"})
        if (!witnessMatches(kind, witness)
            && Query(sql, "SELECT 1 FROM history_listen WHERE history_rid=?1 AND witness=?2 LIMIT 1", row, witness).next())
            fail(CoreErrorCode::Rejected, "LISTEN-WITNESS");
    write(sql, "INSERT INTO history_lineage VALUES(?1,?2,?3)", row, textMember(body, "listener"), kind);
}

void indexListen(const Database &sql, RowId row, const Value &body)
{
    const auto source = member(body, "source");
    const auto time = member(member(body, "at"), "utc");
    const auto order = orderKey(time ? std::optional(ViewTime::read(time)) : std::nullopt);
    const auto history = intern(sql, textMember(body, "history"));
    const auto witness = textMember(body, "witness");
    Query lineage(sql, "SELECT kind FROM history_lineage WHERE rid=?1", history);
    if (lineage.next() && !witnessMatches(lineage.text(0), witness))
        fail(CoreErrorCode::Rejected, "LISTEN-WITNESS");
    write(sql, R"(INSERT INTO history_listen VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)
        ON CONFLICT(rid) DO UPDATE SET recording_id=excluded.recording_id,file_id=excluded.file_id,
            listing_id=excluded.listing_id,connection_id=excluded.connection_id)", row, history, ByteView(order),
        textMember(body, "id"), witness, reference(&body, "recording"), reference(source, "file"),
        reference(source, "listing"), reference(source, "connection"));
}

enum class Edge : RowId { Pending, Effective, CrossKey, Cycle };

void projectHeads(const Database &sql, RowId key, GraphBudget &budget)
{
    struct Parent {
        RowId child, parent;
        Edge disposition;
        std::optional<ClaimArc> arc;
    };
    std::vector<Parent> parents;
    std::map<RowId, std::size_t> vertices;
    std::vector<ClaimArc> arcs;
    const auto vertex = [&](RowId row) { return vertices.try_emplace(row, vertices.size()).first->second; };
    Query rows(sql, R"(SELECT p.child,p.parent,t.k FROM history_parent p
        LEFT JOIN history_revision t ON t.rid=p.parent WHERE p.k=?1)", key);
    while (rows.next()) {
        budget.step();
        const auto child = rows.integer(0), parent = rows.integer(1);
        if (!rows.null(2) && rows.integer(2) == key) {
            const ClaimArc arc{vertex(child), vertex(parent)};
            arcs.push_back(arc);
            parents.push_back({child, parent, Edge::Effective, arc});
        } else {
            parents.push_back({child, parent, rows.null(2) ? Edge::Pending : Edge::CrossKey, std::nullopt});
        }
    }
    std::ranges::sort(arcs);
    const auto components = claimComponents(vertices.size(), arcs, std::pmr::get_default_resource(),
        [&] { budget.step(); });
    for (auto &parent : parents) {
        budget.step();
        if (parent.arc && components[parent.arc->from] == components[parent.arc->to])
            parent.disposition = Edge::Cycle;
        write(sql, R"(UPDATE history_parent SET disposition=?1 WHERE child=?2 AND parent=?3 AND disposition<>?1)",
            static_cast<RowId>(parent.disposition), parent.child, parent.parent);
    }
    // Bound even keys with many concurrent revisions and no parents.
    Query revisions(sql, "SELECT rid FROM history_revision WHERE k=?1", key);
    while (revisions.next()) budget.step();

    write(sql, "DELETE FROM history_head WHERE k=?1", key);
    write(sql, R"(INSERT INTO history_head SELECT v.k,v.rid FROM history_revision v
        WHERE v.k=?1 AND NOT EXISTS(SELECT 1 FROM history_parent p
            WHERE p.parent=v.rid AND p.k=v.k AND p.disposition=1))", key);
}

std::optional<RowId> keyRow(const Database &sql, std::string_view kind, std::string_view first,
    std::string_view second, std::string_view third)
{
    Query row(sql, "SELECT k FROM history_assertion_key WHERE kind=?1 AND first=?2 AND second=?3 AND third=?4",
        kind, first, second, third);
    return row.next() ? std::optional(row.integer(0)) : std::nullopt;
}

void indexRevision(const Database &sql, RecordKind kind, RowId row, const Value &body,
    std::set<RowId> &affected, GraphBudget &budget)
{
    const auto name = recordName(kind);
    const auto first = textMember(body, kind == Link ? "from" : "listener");
    const auto second = textMember(body, kind == Link ? "relation" : "subject");
    const auto third = textMember(body, kind == Link ? "to" : "kind");
    write(sql, R"(INSERT INTO history_assertion_key(kind,first,second,third) VALUES(?1,?2,?3,?4)
        ON CONFLICT(kind,first,second,third) DO NOTHING)", name, first, second, third);
    const auto key = keyRow(sql, name, first, second, third);
    if (!key) fail(CoreErrorCode::Storage, "Missing History assertion key");
    write(sql, "INSERT INTO history_revision VALUES(?1,?2,?3)", row, *key, textMember(body, "state"));
    if (kind == Annotation) {
        const auto edit = textMember(body, "edit");
        if (!edit.empty()) {
            write(sql, "INSERT INTO history_count_edit VALUES(?1,?2)", edit, row);
            if (const auto origin = textMember(body, "origin"); !origin.empty())
                write(sql, "INSERT OR IGNORE INTO history_count_edit_origin VALUES(?1,?2)", origin, edit);
        }
    }
    affected.insert(*key);
    for (const auto &value : items(member(body, "supersedes"))) {
        budget.step();
        const auto id = asText(value);
        const auto parent = intern(sql, id);
        write(sql, R"(INSERT INTO history_parent(child,parent,k) VALUES(?1,?2,?3)
            ON CONFLICT(child,parent) DO NOTHING)", row, parent, *key);
    }
    RowId position = 0;
    for (const auto &value : items(member(body, "cites"))) {
        budget.step();
        const auto id = asText(value);
        write(sql, "INSERT INTO history_citation VALUES(?1,?2,?3)", row, position++, id);
    }
    Query waiting(sql, "SELECT DISTINCT k FROM history_parent WHERE parent=?1", row);
    while (waiting.next()) {
        budget.step();
        affected.insert(waiting.integer(0));
    }
}

void requireOwner(const Value &body, RecordKind kind)
{
    if (kind == History || kind == Listen) return;
    const auto subject = textMember(body, kind == Link ? "from" : "subject");
    const auto owner = prefix(subject);
    if (kind == Evidence && textMember(body, "kind") != "rating-context/1" && assertionSubject(owner))
        return;
    if (!historySubject(owner) || (kind == Evidence && textMember(body, "kind") == "rating-context/1"))
        fail(CoreErrorCode::WrongOwner, "Record has a non-History owner");
    if (kind == Link) {
        const auto relation = textMember(body, "relation");
        if (relation != "same-listen" && relation != "listen-of" && referenceRelation(relation))
            fail(CoreErrorCode::WrongOwner, "Link relation belongs to another owner");
    }
}

void checkTypedReferences(Carrier carrier, RecordKind kind, const Value &body)
{
    recordReferences(carrier, kind, body, [](std::string_view id, ReferenceSlot) { checkIdentity(id); });
}

class Admission {
public:
    Admission(const Database &db, const HistoryBatch &input, const Stop &stop)
        : sql(db), batch(input), cancelled(stop), budget(stop) {}
    void add(const HistoryRecord &record);
    void finish();
    bool changed = false;

private:
    const Database &sql;
    const HistoryBatch &batch;
    const Stop &cancelled;
    GraphBudget budget;
    std::set<RowId> affected;
    // Fresh evidence with an assertion as its subject must reach a routed
    // holding. Pending edges use local rids and are checked before commit.
    std::map<RowId, RowId> evidenceOwners;
};

void Admission::add(const HistoryRecord &record)
{
    checkCancelled(cancelled);
    budget.step();
    auto value = decodeRecord(record.body, historyRecordDecodeBudget);
    checkRecordShape(record.kind, value, batch.carrier, batch.profile);
    checkSemanticRecord(record.kind, value);
    requireOwner(value, record.kind);
    checkTypedReferences(batch.carrier, record.kind, value);
    const auto id = textMember(value, "id");
    const auto row = intern(sql, id);
    Query existing(sql, "SELECT body FROM history_record WHERE rid=?1", row);
    if (existing.next()) {
        const auto raw = existing.bytes(0);
        if (std::ranges::equal(raw, record.body)) return;
        auto joined = decodeRecord(raw, historyRecordDecodeBudget);
        joinImmutableRecord(record.kind, joined, value);
        auto encoded = encodeRecord(joined);
        if (std::ranges::equal(raw, encoded)) return;
        if (encoded.size() > CatalogueBatch::maxRecordBytes)
            fail(CoreErrorCode::ResourceRefused, "Joined History record exceeds the byte limit");
        checkRecordShape(record.kind, joined, batch.carrier, batch.profile);
        checkSemanticRecord(record.kind, joined);
        checkTypedReferences(batch.carrier, record.kind, joined);
        if (record.kind == Listen) {
            const auto place = textMember(joined, "occurrence");
            if (!place.empty()) {
                Query recovered(sql, "SELECT occurrence FROM history_recovery_occurrence WHERE listen=?1", id);
                if (recovered.next() && recovered.text(0) != place)
                    fail(CoreErrorCode::WrongOwner, "Listen disclosure disagrees with its recovery occurrence");
            }
        }
        write(sql, "UPDATE history_record SET body=?1 WHERE rid=?2", ByteView(encoded), row);
        if (record.kind == Listen) indexListen(sql, row, joined);
    } else {
        write(sql, "INSERT INTO history_record VALUES(?1,?2,?3)", row, recordName(record.kind), record.body);
        if (record.kind == History) indexLineage(sql, row, value);
        if (record.kind == Listen) indexListen(sql, row, value);
        if (record.kind == Link || record.kind == Annotation)
            indexRevision(sql, record.kind, row, value, affected, budget);
        if (record.kind == Evidence) {
            const auto subject = textMember(value, "subject");
            const auto owner = intern(sql, subject);
            write(sql, "INSERT INTO history_evidence VALUES(?1,?2,?3)", row, owner, textMember(value, "kind"));
            if (!batch.verifiedDocument && assertionSubject(prefix(subject))) evidenceOwners.emplace(row, owner);
        }
    }
    indexHistoryProvenance(sql, record.kind, value);
    changed = true;
}

void Admission::finish()
{
    std::set<RowId> walking;
    while (!evidenceOwners.empty()) {
        auto entry = evidenceOwners.begin();
        while (entry != evidenceOwners.end()) {
            budget.step();
            const auto [row, owner] = *entry;
            if (!walking.insert(row).second)
                fail(CoreErrorCode::Unrouted, "History evidence ownership is cyclic");
            entry = evidenceOwners.find(owner);
            if (entry == evidenceOwners.end()
                && !Query(sql, "SELECT 1 FROM history_record WHERE rid=?1", owner).next())
                fail(CoreErrorCode::Unrouted, "History evidence owner could not be established");
        }
        for (const auto row : walking) evidenceOwners.erase(row);
        walking.clear();
    }
    for (const auto key : affected) projectHeads(sql, key, budget);
}

void checkLimit(unsigned limit)
{
    if (limit == 0 || limit > 1000) fail(CoreErrorCode::Rejected, "Invalid History lookup limit");
}

void chargeHolding(const Query &row, std::size_t &remaining)
{
    const auto size = row.bytes(2).size();
    if (size > remaining) fail(CoreErrorCode::ResourceRefused, "History page exceeds the byte limit");
    remaining -= size;
}

AssertionHeads readHeads(const Database &sql, RowId key, LinkStates &states)
{
    GraphBudget budget;
    AssertionHeads result;
    Query rows(sql, R"(SELECT i.public_id,v.state FROM history_head h
        JOIN history_identity i USING(rid) JOIN history_revision v USING(rid) WHERE h.k=?1
        ORDER BY i.public_id)", key);
    while (rows.next()) {
        budget.step();
        result.ids.emplace_back(rows.text(0));
        states.add(rows.text(1));
    }
    Query edges(sql, R"(SELECT c.public_id,p.public_id,e.disposition FROM history_parent e
        JOIN history_identity c ON c.rid=e.child JOIN history_identity p ON p.rid=e.parent
        WHERE e.k=?1 AND e.disposition>=2 ORDER BY e.disposition,c.public_id,p.public_id)", key);
    while (edges.next()) {
        budget.step();
        const auto issue = edges.integer(2) == static_cast<RowId>(Edge::CrossKey) ? ParentIssue::CrossKey : ParentIssue::Cycle;
        result.diagnostics.push_back({issue, std::string(edges.text(0)), std::string(edges.text(1))});
    }
    return result;
}

}

void checkCancelled(const Stop &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "History write cancelled");
}

std::uint64_t historyFrontier(const Database &sql, bool changed)
{
    if (changed) sql.exec("UPDATE history_meta SET frontier=frontier+1 WHERE singleton=1");
    const auto frontier = pragma(sql, "SELECT frontier FROM history_meta WHERE singleton=1");
    return static_cast<std::uint64_t>(frontier);
}

void recordNativeHistory(const Database &sql, RecordKind kind, const Value &body)
{
    const auto raw = encodeRecord(body);
    if (raw.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Native listen exceeds the record byte limit");
    const auto row = intern(sql, textMember(body, "id"));
    write(sql, "INSERT INTO history_record VALUES(?1,?2,?3)", row, recordName(kind), ByteView(raw));
    if (kind == History) indexLineage(sql, row, body);
    else indexListen(sql, row, body);
    indexHistoryProvenance(sql, kind, body);
}

void indexHistoryProvenance(const Database &sql, RecordKind kind, const Value &body)
{
    const auto origin = textMember(body, "origin");
    if (origin.empty()) return;
    const auto index = [&](std::string_view subject) {
        if (!subject.empty())
            write(sql, "INSERT INTO ops_history_provenance VALUES(?1,?2) ON CONFLICT DO NOTHING", origin, subject);
    };
    switch (kind) {
    case Listen: index(textMember(body, "id")); break;
    case Link:
        index(textMember(body, "from"));
        if (textMember(body, "relation") == "same-listen") index(textMember(body, "to"));
        break;
    case Annotation:
    case Evidence: index(textMember(body, "subject")); break;
    default: break;
    }
}

HistoryCommit admitHistory(const Database &sql, const HistoryBatch &batch, const Stop &cancelled)
{
    if (batch.carrier != Carrier::Mhm && batch.carrier != Carrier::Mlb)
        fail(CoreErrorCode::Rejected, "History passage requires a history or bundle carrier");
    if (batch.records.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "History batch exceeds the record count limit");
    auto remaining = CatalogueBatch::maxBytes;
    for (const auto &record : batch.records) {
        if (record.kind == Ext)
            fail(CoreErrorCode::Unrouted, "Extension ownership requires document routing");
        if (record.kind != History && record.kind != Listen && record.kind != Evidence
            && record.kind != Link && record.kind != Annotation)
            fail(CoreErrorCode::WrongOwner, "Record kind belongs to another owner");
        if (record.body.size() > std::min(remaining, CatalogueBatch::maxRecordBytes))
            fail(CoreErrorCode::ResourceRefused, "History batch exceeds the byte limit");
        remaining -= record.body.size();
    }
    Admission admission(sql, batch, cancelled);
    for (const auto kind : {History, Listen, Link, Annotation, Evidence})
        for (const auto &record : batch.records)
            if (kind == record.kind) admission.add(record);
    admission.finish();
    if (batch.verifiedDocument) {
        for (const auto &record : batch.records) {
            if (record.kind != Listen) continue;
            checkCancelled(cancelled);
            const auto body = decodeRecord(record.body, historyRecordDecodeBudget);
            write(sql, R"(INSERT INTO history_timeline
                SELECT l.rid,l.utc_order,l.public_id,0 FROM history_identity i
                JOIN history_listen l ON l.rid=i.rid WHERE i.public_id=?1
                ON CONFLICT(rid) DO NOTHING)", textMember(body, "id"));
            admission.changed |= sqlite3_changes(sql.get()) != 0;
        }
    }
    const auto frontier = historyFrontier(sql, admission.changed);
    checkCancelled(cancelled);
    return {frontier, admission.changed};
}

HistoryCommit acceptHistory(const Database &sql, const HistoryBatch &batch, const Stop &cancelled)
{
    Transaction tx(sql);
    auto outcome = admitHistory(sql, batch, cancelled);
    tx.commit();
    return outcome;
}

std::optional<Holding> findHistory(const Database &sql, std::string_view id)
{
    checkIdentity(id);
    Query row(sql, R"(SELECT i.public_id,r.kind,r.body FROM history_identity i
        JOIN history_record r USING(rid) WHERE i.public_id=?1)", id);
    return row.next() ? std::optional(holding(row)) : std::nullopt;
}

ListenPage readListens(const Database &sql, std::string_view history, unsigned limit,
    const std::optional<ListenCursor> &after)
{
    checkLimit(limit);
    checkIdentity(history, "history");
    constexpr auto first = R"(SELECT l.public_id,r.kind,r.body,l.utc_order FROM history_identity i
        CROSS JOIN history_listen l ON l.history_rid=i.rid JOIN history_record r ON r.rid=l.rid
        WHERE i.public_id=?1 ORDER BY l.utc_order,l.public_id LIMIT ?2)";
    constexpr auto next = R"(SELECT l.public_id,r.kind,r.body,l.utc_order FROM history_identity i
        CROSS JOIN history_listen l ON l.history_rid=i.rid JOIN history_record r ON r.rid=l.rid
        WHERE i.public_id=?1 AND (l.utc_order,l.public_id)>(?3,?4)
        ORDER BY l.utc_order,l.public_id LIMIT ?2)";
    const auto count = static_cast<RowId>(limit) + 1;
    auto rows = [&] {
        if (!after) return Query(sql, first, history, count);
        checkIdentity(after->id, "listen");
        const auto order = orderKey(after->utc);
        return Query(sql, next, history, count, ByteView(order), after->id);
    }();
    ListenPage page;
    std::optional<ListenCursor> last;
    auto remaining = CatalogueBatch::maxBytes;
    while (rows.next()) {
        if (page.records.size() == limit) {
            page.next = std::move(last);
            break;
        }
        chargeHolding(rows, remaining);
        last = ListenCursor{orderTime(rows.bytes(3)), std::string(rows.text(0))};
        page.records.push_back(holding(rows));
    }
    return page;
}

std::vector<Holding> readHistoryEvidence(const Database &sql, std::string_view subject, std::string_view kind,
    unsigned limit)
{
    checkLimit(limit);
    checkIdentity(subject);
    if (!isKindName(kind)) fail(CoreErrorCode::Rejected, "Invalid History evidence kind");
    Query rows(sql, R"(SELECT i.public_id,r.kind,r.body FROM history_identity s
        CROSS JOIN history_evidence e ON e.subject_rid=s.rid JOIN history_record r ON r.rid=e.rid
        JOIN history_identity i ON i.rid=e.rid WHERE s.public_id=?1 AND e.kind=?2 ORDER BY e.rid LIMIT ?3)",
        subject, kind, static_cast<RowId>(limit));
    std::vector<Holding> found;
    auto remaining = CatalogueBatch::maxBytes;
    while (rows.next()) {
        chargeHolding(rows, remaining);
        found.push_back(holding(rows));
    }
    return found;
}

LinkHeads readHistoryHeads(const Database &sql, const LinkKey &key)
{
    checkIdentity(key.from);
    const auto *target = std::get_if<EntityTarget>(&key.to);
    const auto term = target ? std::string_view(target->id) : std::get<LiteralTarget>(key.to).text;
    if (key.relation.empty() || referenceRelation(key.relation) != (target != nullptr))
        fail(CoreErrorCode::Rejected, "Invalid History link key");
    if (target) checkIdentity(term);
    if (key.relation.size() > CatalogueBatch::maxRecordBytes || term.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "History link key exceeds the byte limit");
    const auto row = keyRow(sql, "link", key.from, key.relation, term);
    if (!row) return {};
    LinkStates states;
    auto heads = readHeads(sql, *row, states);
    const auto summary = states.summary();
    return {std::move(heads), summary.state, summary.negative};
}

AssertionHeads readHistoryHeads(const Database &sql, const AnnotationKey &key)
{
    checkIdentity(key.listener, "listener");
    checkIdentity(key.subject);
    if (!isKindName(key.kind)) fail(CoreErrorCode::Rejected, "Invalid History annotation key");
    const auto row = keyRow(sql, "annotation", key.listener, key.subject, key.kind);
    LinkStates states;
    return row ? readHeads(sql, *row, states) : AssertionHeads{};
}

std::vector<std::string> readHistoryCitations(const Database &sql, std::string_view revision, unsigned limit)
{
    checkLimit(limit);
    checkIdentity(revision);
    Query rows(sql, R"(SELECT c.target_id FROM history_identity i CROSS JOIN history_citation c ON c.revision=i.rid
        WHERE i.public_id=?1 ORDER BY c.position LIMIT ?2)", revision, static_cast<RowId>(limit));
    std::vector<std::string> found;
    while (rows.next()) found.emplace_back(rows.text(0));
    return found;
}

}
