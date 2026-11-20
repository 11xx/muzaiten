#include "domain/CoreGraph.h"

#include "musicdata/ReaderRules.h"

#include <algorithm>
#include <map>

namespace muzaiten::domain::detail {
namespace {

using musicdata::RecordKind;
using Scope = AssertionTrust::Scope;

std::string_view relationName(AliasRelation relation)
{
    switch (relation) {
    case AliasRelation::SameAs: return "same-as";
    case AliasRelation::SameListener: return "same-listener";
    }
    fail(CoreErrorCode::Rejected, "Invalid Core alias relation");
}

struct AliasEdge {
    RowId from, to;
    musicdata::ViewLink view;
};

struct Component {
    std::set<RowId> members;
    RowId canonical = 0;
    std::vector<std::pair<RowId, AliasInertReason>> inert;
};

bool verified(const Database &db, RowId member, std::string_view id, const GraphTrust &trust, GraphBudget &budget)
{
    if (trust.scope == Scope::Installation && trust.ignoredLinkRule.empty())
        return Query(db, "SELECT 1 FROM link_key WHERE from_rid=?1 AND verifies=1 LIMIT 1", member).next();
    Query rows(db, "SELECT k,to_term FROM link_key WHERE from_rid=?1 AND relation='identified-by'", member);
    while (rows.next()) {
        budget.step();
        budget.bytes(rows.text(1).size());
        if (verifiesAuthority(id, rows.text(1), keyHeads(db, {RecordKind::Link, rows.integer(0)}, trust, budget)))
            return true;
    }
    return false;
}

Component buildComponent(const Database &db, AliasSeed seed, const GraphTrust &trust, GraphBudget &budget)
{
    Component result;
    if (trust.scope == Scope::Selected && trust.origins.empty()) return result;
    const auto relation = relationName(seed.relation);
    const bool installed = trust.scope == Scope::Installation && trust.ignoredLinkRule.empty();
    std::map<RowId, AliasEdge> edges;
    std::set<RowId> excluded;
    std::vector<RowId> pending{seed.member};
    result.members.insert(seed.member);

    const auto outgoing = installed
        ? R"(SELECT k,from_rid,to_rid,state,negative FROM link_key INDEXED BY alias_from_active
            WHERE from_rid=?1 AND relation=?2 AND to_rid IS NOT NULL AND state>=2)"
        : R"(SELECT k,from_rid,to_rid,state,negative FROM link_key
            WHERE from_rid=?1 AND relation=?2 AND to_rid IS NOT NULL)";
    const auto incoming = installed
        ? R"(SELECT k,from_rid,to_rid,state,negative FROM link_key INDEXED BY alias_to_active
            WHERE to_rid=?1 AND relation=?2 AND to_rid IS NOT NULL AND state>=2)"
        : R"(SELECT k,from_rid,to_rid,state,negative FROM link_key
            WHERE to_rid=?1 AND relation=?2 AND to_rid IS NOT NULL)";
    while (!pending.empty()) {
        budget.step();
        const auto focus = pending.back();
        pending.pop_back();
        for (auto sql : {outgoing, incoming}) {
            Query rows(db, sql, focus, relation);
            while (rows.next()) {
                budget.step();
                const auto key = rows.integer(0);
                const auto from = rows.integer(1);
                const auto to = rows.integer(2);
                if (edges.contains(key)) continue;

                std::vector<GraphHead> heads;
                musicdata::ViewLink view{static_cast<LinkState>(rows.integer(3)), rows.integer(4) != 0};
                if (!installed) {
                    heads = keyHeads(db, {RecordKind::Link, key}, trust, budget);
                    if (!trust.ignoredLinkRule.empty())
                        std::erase_if(heads, [](const GraphHead &head) {
                            return head.state == "accepted" && head.privateDerived;
                        });
                    view = summarize(heads);
                }
                edges.emplace(key, AliasEdge{from, to, view});
                if (view.state != LinkState::Accepted) continue;
                const auto other = from == focus ? to : from;
                if (result.members.insert(other).second) pending.push_back(other);
                if (seed.relation == AliasRelation::SameAs) {
                    if (installed) heads = storedHeads(db, {RecordKind::Link, key}, budget);
                    for (const auto &head : heads)
                        if (head.privateEndpoint) excluded.insert(*head.privateEndpoint);
                }
            }
        }
    }
    if (result.members.size() == 1) return {};

    const auto internalNegative = [&](const AliasEdge &edge) {
        return edge.view.negative && result.members.contains(edge.from) && result.members.contains(edge.to);
    };
    const bool contradicted = std::ranges::any_of(edges, [&](const auto &entry) {
        return internalNegative(entry.second);
    });

    if (!contradicted) {
        std::string best;
        bool authority = false;
        for (const auto member : result.members) {
            budget.step();
            if (excluded.contains(member)) continue;
            auto id = publicId(db, member);
            const bool verifies = seed.relation == AliasRelation::SameAs && verified(db, member, id, trust, budget);
            if (best.empty() || verifies > authority || (verifies == authority && id < best)) {
                best = std::move(id);
                authority = verifies;
                result.canonical = member;
            }
        }
    }

    for (const auto &[key, edge] : edges) {
        if (internalNegative(edge)) result.inert.emplace_back(key, AliasInertReason::Negative);
        else if (edge.view.state == LinkState::Conflicted) result.inert.emplace_back(key, AliasInertReason::Conflicted);
        else if (edge.view.state == LinkState::Accepted && !result.canonical) {
            result.inert.emplace_back(key, contradicted ? AliasInertReason::Contradicted : AliasInertReason::NoCanonical);
        }
    }
    return result;
}

void putComponent(const Database &db, AliasRelation relation, const Component &component)
{
    const auto name = relationName(relation);
    const auto root = *component.members.begin();
    for (const auto member : component.members) {
        write(db, "INSERT INTO alias VALUES(?1,?2,?3,?4)",
            name, member, root, component.canonical ? component.canonical : member);
    }
    for (const auto &[key, reason] : component.inert) {
        write(db, "INSERT INTO alias_inert VALUES(?1,?2,?3,?4)",
            name, root, key, static_cast<RowId>(reason));
    }
}

AliasGroup storedGroup(const Database &db, std::string_view relation, RowId member, std::string_view id,
    GraphBudget &budget)
{
    AliasGroup group{std::string(id), {}, {}};
    Query row(db, "SELECT pre_rid,canon_rid FROM alias WHERE relation=?1 AND member_rid=?2", relation, member);
    if (!row.next()) {
        group.members.emplace_back(id);
        return group;
    }
    group.canonical = publicId(db, row.integer(1));
    Query rows(db, R"(SELECT i.public_id FROM alias a JOIN identity i ON i.rid=a.member_rid
        WHERE a.relation=?1 AND a.canon_rid=?2)", relation, row.integer(1));
    while (rows.next()) {
        budget.step();
        budget.bytes(rows.text(0).size());
        group.members.emplace_back(rows.text(0));
    }
    Query inert(db, "SELECT k,reason FROM alias_inert WHERE relation=?1 AND pre_rid=?2", relation, row.integer(0));
    while (inert.next()) {
        budget.step();
        group.inert.push_back({publicLinkKey(db, inert.integer(0), budget), static_cast<AliasInertReason>(inert.integer(1))});
    }
    return group;
}

}

void reprojectAliases(const Database &db, const std::set<AliasSeed> &seeds, CoreInvalidation &scope, GraphBudget &budget)
{
    std::set<AliasSeed> oldRoots;
    auto affected = seeds;
    for (const auto &[relation, member] : seeds) {
        budget.step();
        Query row(db, "SELECT pre_rid FROM alias WHERE relation=?1 AND member_rid=?2", relationName(relation), member);
        if (row.next()) oldRoots.insert({relation, row.integer(0)});
    }
    for (const auto &[relation, root] : oldRoots) {
        const auto name = relationName(relation);
        Query rows(db, "SELECT member_rid FROM alias WHERE relation=?1 AND pre_rid=?2", name, root);
        while (rows.next()) {
            budget.step();
            affected.insert({relation, rows.integer(0)});
        }
        write(db, "DELETE FROM alias_inert WHERE relation=?1 AND pre_rid=?2", name, root);
        write(db, "DELETE FROM alias WHERE relation=?1 AND pre_rid=?2", name, root);
    }

    std::set<AliasSeed> done;
    for (const auto &seed : affected) {
        budget.step();
        if (!done.insert(seed).second) continue;
        const auto component = buildComponent(db, seed, GraphTrust{}, budget);
        if (component.members.empty()) continue;
        for (auto member : component.members) done.insert({seed.relation, member});
        putComponent(db, seed.relation, component);
    }
    for (const auto &[relation, member] : done) {
        auto id = publicId(db, member);
        budget.bytes(id.size());
        scope.aliases.push_back({relation, std::move(id)});
    }
}

AliasGroup readCanonical(const Database &db, AliasRelation relation, std::string_view id,
    const GraphTrust &trust, GraphBudget &budget)
{
    budget.step();
    const auto name = relationName(relation);
    checkIdentity(id, relation == AliasRelation::SameListener ? "listener" : std::string_view{});
    if (relation == AliasRelation::SameAs && !coreCatalogueOwnerKind(musicdata::prefix(id)))
        fail(CoreErrorCode::WrongOwner, "Identity is outside Core catalogue alias scope");
    const auto member = identityRow(db, id);
    if (!member) return {std::string(id), {std::string(id)}, {}};
    AliasGroup result;
    if (trust.scope == Scope::Installation && trust.ignoredLinkRule.empty()) {
        result = storedGroup(db, name, *member, id, budget);
    } else {
        const auto component = buildComponent(db, {relation, *member}, trust, budget);
        if (component.canonical) {
            result.canonical = publicId(db, component.canonical);
            for (const auto row : component.members) {
                auto value = publicId(db, row);
                budget.bytes(value.size());
                result.members.push_back(std::move(value));
            }
        } else {
            result.canonical = id;
            result.members.emplace_back(id);
        }
        for (const auto &[key, reason] : component.inert)
            result.inert.push_back({publicLinkKey(db, key, budget), reason});
    }
    std::ranges::sort(result.members);
    std::ranges::sort(result.inert);
    return result;
}

}
