#include "domain/CoreGraph.h"

#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <format>
#include <limits>
#include <map>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;
using Scope = AssertionTrust::Scope;

enum class Edge { Pending, Effective, CrossKey, Cycle };

RowId number(auto value)
{
    return static_cast<RowId>(value);
}

std::string_view targetTerm(const LinkKey &key)
{
    if (const auto *target = std::get_if<EntityTarget>(&key.to)) return target->id;
    return std::get<LiteralTarget>(key.to).text;
}

void checkKey(const LinkKey &key)
{
    checkIdentity(key.from);
    const auto term = targetTerm(key);
    if (key.relation.size() > CatalogueBatch::maxRecordBytes || term.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Core link key exceeds the byte limit");
    const bool reference = referenceRelation(key.relation);
    if (key.relation.empty() || reference != std::holds_alternative<EntityTarget>(key.to))
        fail(CoreErrorCode::Rejected, "Invalid Core link target domain");
    if (reference) checkIdentity(term);
}

void checkKey(const AnnotationKey &key)
{
    checkIdentity(key.listener, "listener");
    checkIdentity(key.subject);
    if (key.kind.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Core annotation key exceeds the byte limit");
    if (!isKindName(key.kind)) fail(CoreErrorCode::Rejected, "Invalid Core annotation kind");
}

std::optional<RowId> lookup(const Database &db, const LinkKey &key)
{
    Query row(db, R"(SELECT k FROM identity i JOIN link_key k ON k.from_rid=i.rid
        WHERE i.public_id=?1 AND k.relation=?2 AND k.to_term=?3)", key.from, key.relation, targetTerm(key));
    return row.next() ? std::optional(row.integer(0)) : std::nullopt;
}

std::optional<RowId> lookup(const Database &db, const AnnotationKey &key)
{
    Query row(db, R"(SELECT k FROM identity l CROSS JOIN identity s JOIN annotation_key k
        ON k.listener_rid=l.rid AND k.subject_rid=s.rid
        WHERE l.public_id=?1 AND s.public_id=?2 AND k.kind=?3)", key.listener, key.subject, key.kind);
    return row.next() ? std::optional(row.integer(0)) : std::nullopt;
}

AnnotationKey publicAnnotationKey(const Database &db, RowId key, GraphBudget &budget)
{
    Query row(db, R"(SELECT l.public_id,s.public_id,k.kind FROM annotation_key k
        JOIN identity l ON l.rid=k.listener_rid JOIN identity s ON s.rid=k.subject_rid WHERE k.k=?1)", key);
    if (!row.next()) fail(CoreErrorCode::Storage, "Missing Core annotation key");
    budget.bytes(row.text(0).size() + row.text(1).size() + row.text(2).size());
    return {std::string(row.text(0)), std::string(row.text(1)), std::string(row.text(2))};
}

void resolveParents(const Database &db, RevisionKey key, GraphBudget &budget)
{
    const auto tables = revisionTables(key.kind);
    std::map<RowId, std::size_t> revisions;
    std::vector<ClaimArc> sameKey;
    struct ParentEdge {
        RowId child, parent;
        Edge current, resolved;
        std::optional<ClaimArc> arc;
    };
    std::vector<ParentEdge> parents;
    Query rows(db, std::format(R"(SELECT p.child,p.parent,p.disposition,target.k
        FROM {} p LEFT JOIN {} target ON target.rid=p.parent WHERE p.k=?1)",
        tables.parent, tables.revision), key.row);
    const auto vertex = [&](RowId rid) { return revisions.try_emplace(rid, revisions.size()).first->second; };
    while (rows.next()) {
        budget.step();
        ParentEdge edge{rows.integer(0), rows.integer(1), static_cast<Edge>(rows.integer(2)),
            Edge::Pending, std::nullopt};
        if (!rows.null(3)) {
            if (rows.integer(3) == key.row) {
                edge.arc = ClaimArc{vertex(edge.child), vertex(edge.parent)};
                sameKey.push_back(*edge.arc);
            } else {
                edge.resolved = Edge::CrossKey;
            }
        }
        parents.push_back(edge);
    }
    std::ranges::sort(sameKey);
    const auto components = claimComponents(revisions.size(), sameKey, std::pmr::get_default_resource(),
        [&] { budget.step(); });
    const auto update = std::format("UPDATE {} SET disposition=?1 WHERE child=?2 AND parent=?3", tables.parent);
    for (auto &edge : parents) {
        budget.step();
        if (edge.arc) {
            const auto [child, parent] = *edge.arc;
            edge.resolved = components[child] == components[parent] ? Edge::Cycle : Edge::Effective;
        }
        if (edge.resolved != edge.current)
            write(db, update, number(edge.resolved), edge.child, edge.parent);
    }
}

GraphHead readHead(const Query &row, GraphBudget &budget)
{
    budget.bytes(row.text(1).size() + row.text(2).size());
    return {row.integer(0), std::string(row.text(1)), std::string(row.text(2)),
        row.null(3) ? std::nullopt : std::optional(row.integer(3)), row.integer(4) != 0};
}

std::string_view privateFields(RecordKind kind)
{
    return kind == Link ? "v.private_rid,v.private_derived" : "NULL,0";
}

bool storedTrust(const Database &db, RowId origin)
{
    return Query(db, "SELECT 1 FROM principal_trust WHERE origin_rid=?1 LIMIT 1", origin).next();
}

AssertionHeads publicHeads(const Database &db, RevisionKey key, std::vector<GraphHead> heads, GraphBudget &budget)
{
    AssertionHeads result;
    for (auto &head : heads)
        result.ids.push_back(std::move(head.id));
    std::ranges::sort(result.ids);
    Query rows(db, std::format(R"(SELECT p.disposition,c.public_id,i.public_id
        FROM {} p JOIN identity c ON c.rid=p.child JOIN identity i ON i.rid=p.parent
        WHERE p.k=?1 AND p.disposition>=2)", revisionTables(key.kind).parent), key.row);
    while (rows.next()) {
        budget.step();
        budget.bytes(rows.text(1).size() + rows.text(2).size());
        const auto reason = rows.integer(0) == number(Edge::CrossKey) ? ParentIssue::CrossKey : ParentIssue::Cycle;
        result.diagnostics.push_back({reason, std::string(rows.text(1)), std::string(rows.text(2))});
    }
    std::ranges::sort(result.diagnostics);
    return result;
}

void projectLink(const Database &db, RowId key, std::span<const GraphHead> heads,
    GraphChanges &changes, GraphBudget &budget)
{
    Query row(db, R"(SELECT k.from_rid,k.relation,k.to_rid,s.public_id,k.to_term
        FROM link_key k JOIN identity s ON s.rid=k.from_rid WHERE k.k=?1)", key);
    if (!row.next()) fail(CoreErrorCode::Storage, "Missing Core link key");
    const auto relation = row.text(1);
    const auto source = row.integer(0);
    const auto state = summarize(heads);
    const bool verifies = relation == "identified-by" && verifiesAuthority(row.text(3), row.text(4), heads);
    write(db, "UPDATE link_key SET state=?1,negative=?2,verifies=?3 WHERE k=?4",
        number(state.state), number(state.negative), number(verifies), key);
    if (relation == "same-as" || relation == "same-listener") {
        const auto alias = relation == "same-as" ? AliasRelation::SameAs : AliasRelation::SameListener;
        budget.step(2);
        changes.aliases.insert({alias, source});
        changes.aliases.insert({alias, row.integer(2)});
    } else if (relation == "identified-by") {
        budget.step();
        changes.aliases.insert({AliasRelation::SameAs, source});
    }
}

}

RevisionTables revisionTables(musicdata::RecordKind kind)
{
    if (kind == Link) return {"link", "link_parent", "link_head"};
    return {"annotation", "annotation_parent", "annotation_head"};
}

void GraphBudget::step(std::size_t count)
{
    if (stop && stop()) fail(CoreErrorCode::Cancelled, "Core graph operation cancelled");
    if (count > remainingRows) fail(CoreErrorCode::ResourceRefused, "Core graph exceeds the work limit");
    remainingRows -= count;
}

void GraphBudget::bytes(std::size_t count)
{
    if (count > remainingBytes) fail(CoreErrorCode::ResourceRefused, "Core graph exceeds the byte limit");
    remainingBytes -= count;
}

std::optional<RowId> identityRow(const Database &db, std::string_view id)
{
    Query row(db, "SELECT rid FROM identity WHERE public_id=?1", id);
    return row.next() ? std::optional(row.integer(0)) : std::nullopt;
}

std::string publicId(const Database &db, RowId row)
{
    Query value(db, "SELECT public_id FROM identity WHERE rid=?1", row);
    if (!value.next() || value.null(0)) fail(CoreErrorCode::Storage, "Missing Core identity");
    return std::string(value.text(0));
}

void checkIdentity(std::string_view id, std::string_view kind)
{
    const auto parsed = TypeId::parse(id);
    if (!kind.empty() && parsed.prefix != kind) fail(CoreErrorCode::Rejected, "ID-KIND");
}

void checkTrust(AssertionTrust trust)
{
    if (trust.origins.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Core trust selection exceeds the origin limit");
    if (trust.scope != Scope::Installation && trust.scope != Scope::All && trust.scope != Scope::Selected)
        fail(CoreErrorCode::Rejected, "Invalid Core trust policy");
    if (trust.scope != Scope::Selected && !trust.origins.empty())
        fail(CoreErrorCode::Rejected, "Origins require a selected Core trust policy");
    for (const auto &origin : trust.origins) checkIdentity(origin, "origin");
}

std::vector<GraphHead> keyHeads(const Database &db, RevisionKey key, const GraphTrust &trust, GraphBudget &budget)
{
    if (trust.scope == Scope::Selected && trust.origins.empty()) return {};
    const auto tables = revisionTables(key.kind);
    std::map<RowId, GraphHead> admitted;
    const bool filterRule = key.kind == Link && !trust.ignoredLinkRule.empty();
    const bool filterOwned = key.kind == Link && !trust.ignoredBindingRule.empty();
    Query revisions(db, std::format(R"(SELECT v.rid,i.public_id,v.state,{},o.public_id,
        EXISTS(SELECT 1 FROM principal_trust t WHERE t.origin_rid=v.origin_rid),{}
        FROM {} v JOIN identity i ON i.rid=v.rid JOIN identity o ON o.rid=v.origin_rid {}
        WHERE v.k=?1)", privateFields(key.kind), filterRule ? "r.body" : "NULL", tables.revision,
        filterRule ? "JOIN record r ON r.rid=v.rid" : ""), key.row);
    while (revisions.next()) {
        budget.step();
        if (trust.scope == Scope::All
            || (trust.scope == Scope::Installation && revisions.integer(6))
            || (trust.scope == Scope::Selected && trust.origins.contains(revisions.text(5)))) {
            if (filterRule && textMember(budget.decode(revisions.bytes(7)), "rule") == trust.ignoredLinkRule)
                continue;
            if (filterOwned && Query(db, "SELECT 1 FROM ops_binding_revision WHERE revision=?1 AND rule=?2",
                    revisions.integer(0), trust.ignoredBindingRule).next())
                continue;
            admitted.emplace(revisions.integer(0), readHead(revisions, budget));
        }
    }
    if (admitted.empty()) return {};
    Query edges(db, std::format("SELECT child,parent FROM {} WHERE k=?1 AND disposition=1", tables.parent), key.row);
    std::set<RowId> retired;
    while (edges.next()) {
        budget.step();
        if (admitted.contains(edges.integer(0))) retired.insert(edges.integer(1));
    }
    std::vector<GraphHead> heads;
    for (auto &[row, head] : admitted)
        if (!retired.contains(row)) heads.push_back(std::move(head));
    return heads;
}

std::vector<GraphHead> storedHeads(const Database &db, RevisionKey key, GraphBudget &budget)
{
    const auto tables = revisionTables(key.kind);
    Query rows(db, std::format(R"(SELECT v.rid,i.public_id,v.state,{} FROM {} h
        JOIN {} v ON v.rid=h.rid JOIN identity i ON i.rid=h.rid WHERE h.k=?1)",
        privateFields(key.kind), tables.head, tables.revision), key.row);
    std::vector<GraphHead> heads;
    while (rows.next()) {
        budget.step();
        heads.push_back(readHead(rows, budget));
    }
    return heads;
}

ViewLink summarize(std::span<const GraphHead> heads)
{
    LinkStates states;
    for (const auto &head : heads) states.add(head.state);
    return states.summary();
}

bool verifiesAuthority(std::string_view id, std::string_view identifier, std::span<const GraphHead> heads)
{
    if (heads.empty() || std::ranges::any_of(heads, [](const GraphHead &head) {
        return head.state != "accepted" || head.privateDerived;
    })) return false;
    try {
        return TypeId::forAuthorityRecord(identifier).format() == id;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "IDENTIFIER-PROFILE") throw;
        return false;
    }
}

std::optional<RowId> exactLinkKey(const Database &db, const LinkKey &key)
{
    return lookup(db, key);
}

LinkKey publicLinkKey(const Database &db, RowId key, GraphBudget &budget)
{
    Query row(db, R"(SELECT s.public_id,k.relation,k.to_term,k.to_rid FROM link_key k
        JOIN identity s ON s.rid=k.from_rid WHERE k.k=?1)", key);
    if (!row.next()) fail(CoreErrorCode::Storage, "Missing Core link key");
    budget.bytes(row.text(0).size() + row.text(1).size() + row.text(2).size());
    LinkKey result{std::string(row.text(0)), std::string(row.text(1)), EntityTarget{}};
    if (row.null(3)) result.to = LiteralTarget{std::string(row.text(2))};
    else result.to = EntityTarget{std::string(row.text(2))};
    return result;
}

CoreInvalidation reprojectGraph(const Database &db, GraphChanges &changes, GraphBudget &budget)
{
    for (const auto &key : changes.causal) resolveParents(db, key, budget);
    CoreInvalidation scope;
    for (const auto &key : changes.keys) {
        budget.step();
        const auto tables = revisionTables(key.kind);
        const auto heads = keyHeads(db, key, GraphTrust{}, budget);
        write(db, std::format("DELETE FROM {} WHERE k=?1", tables.head), key.row);
        const auto insertHead = std::format("INSERT INTO {} VALUES(?1,?2)", tables.head);
        for (const auto &head : heads) write(db, insertHead, key.row, head.row);
        if (key.kind == Link) {
            projectLink(db, key.row, heads, changes, budget);
            scope.links.push_back(publicLinkKey(db, key.row, budget));
        } else {
            scope.annotations.push_back(publicAnnotationKey(db, key.row, budget));
        }
    }
    reprojectAliases(db, changes.aliases, scope, budget);
    std::ranges::sort(scope.links);
    std::ranges::sort(scope.annotations);
    std::ranges::sort(scope.aliases);
    return scope;
}

std::uint64_t commitFrontier(const Database &db, bool changed)
{
    const auto frontier = readInstallation(db).frontier;
    if (!changed) return frontier;
    if (frontier >= static_cast<std::uint64_t>(std::numeric_limits<RowId>::max()))
        fail(CoreErrorCode::Storage, "Core mutation frontier exhausted");
    write(db, "UPDATE core_meta SET frontier=frontier+1 WHERE singleton=1");
    return frontier + 1;
}

LinkHeads readLinkHeads(const Database &db, const LinkKey &key, AssertionTrust trust)
{
    checkTrust(trust);
    checkKey(key);
    const auto row = lookup(db, key);
    if (!row) return {};
    const RevisionKey index{Link, *row};
    GraphBudget budget;
    if (trust.scope == Scope::Installation) {
        Query state(db, "SELECT state,negative FROM link_key WHERE k=?1", *row);
        if (!state.next()) fail(CoreErrorCode::Storage, "Missing Core link summary");
        return {publicHeads(db, index, storedHeads(db, index, budget), budget),
            static_cast<LinkState>(state.integer(0)), state.integer(1) != 0};
    }
    auto heads = keyHeads(db, index, GraphTrust(trust), budget);
    const auto view = summarize(heads);
    return {publicHeads(db, index, std::move(heads), budget), view.state, view.negative};
}

AssertionHeads readAnnotationHeads(const Database &db, const AnnotationKey &key, AssertionTrust trust)
{
    checkTrust(trust);
    checkKey(key);
    const auto row = lookup(db, key);
    if (!row) return {};
    const RevisionKey index{Annotation, *row};
    GraphBudget budget;
    auto heads = trust.scope == Scope::Installation ? storedHeads(db, index, budget)
                                                   : keyHeads(db, index, GraphTrust(trust), budget);
    return publicHeads(db, index, std::move(heads), budget);
}

CatalogueCommit changeUserTrust(const Database &db, std::string_view origin, UserTrust decision,
    const std::function<bool()> &cancelled)
{
    checkIdentity(origin, "origin");
    if (decision != UserTrust::Grant && decision != UserTrust::Revoke)
        fail(CoreErrorCode::Rejected, "Invalid Core trust decision");
    GraphBudget budget(cancelled);
    budget.step();
    auto id = identityRow(db, origin);
    if (!id && decision == UserTrust::Grant) {
        write(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,'origin')", origin);
        id = db.inserted();
    }
    GraphChanges changes;
    bool changed = false;
    std::optional<OriginTrustChange> trustChange;
    if (id) {
        Query originKind(db, R"(SELECT i.required_kind,r.kind FROM identity i LEFT JOIN record r USING(rid)
            WHERE i.rid=?1)", *id);
        if (!originKind.next() || !originKind.null(1)
            || (!originKind.null(0) && originKind.text(0) != "origin"))
            fail(CoreErrorCode::Rejected, "ID-KIND");
        const bool before = storedTrust(db, *id);
        if (decision == UserTrust::Grant) {
            write(db, "INSERT INTO principal_trust VALUES(?1,'user') ON CONFLICT DO NOTHING", *id);
        } else {
            write(db, "DELETE FROM principal_trust WHERE origin_rid=?1 AND basis='user'", *id);
        }
        changed = sqlite3_changes(db.get()) != 0;
        if (changed && before != storedTrust(db, *id)) {
            trustChange = OriginTrustChange{std::string(origin), !before};
            for (const auto kind : {Link, Annotation}) {
                Query keys(db, std::format("SELECT DISTINCT k FROM {} WHERE origin_rid=?1",
                    revisionTables(kind).revision), *id);
                while (keys.next()) {
                    budget.step();
                    changes.keys.insert({kind, keys.integer(0)});
                }
            }
        }
    }
    auto scope = reprojectGraph(db, changes, budget);
    scope.trust = std::move(trustChange);
    const auto frontier = commitFrontier(db, changed);
    budget.step();
    return {frontier, changed, std::move(scope), {}};
}

}
