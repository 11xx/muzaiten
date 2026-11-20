#include "domain/HistoryCountGraph.h"

#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <algorithm>
#include <tuple>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;

void combineRule(std::string &rule, std::string_view next)
{
    if (rule.empty()) rule = next;
    else if (rule != next) rule = "mixed";
}

RecordingBinding bindingFor(const std::set<std::string> &targets, bool ambiguous)
{
    if (targets.empty()) return {};
    return {ambiguous ? BindingState::Ambiguous : BindingState::Bound,
        ambiguous ? std::nullopt : std::optional(*targets.begin()), {targets.begin(), targets.end()}};
}

}

HistoryCountGraph::HistoryCountGraph(const CoreStore &source, const Database &history, AssertionTrust selection,
    const std::function<bool()> &stop)
    : core(source), db(history), trust(selection), cancelled(stop)
{
    checkTrust(trust);
}

const AliasGroup &HistoryCountGraph::aliases(AliasRelation relation, std::string_view id)
{
    auto &cache = relation == AliasRelation::SameAs ? recordingAliases : listenerAliases;
    if (const auto found = cache.find(id); found != cache.end()) return *found->second;
    checkCancelled(cancelled);
    auto group = std::make_shared<AliasGroup>(checkedResult(core.canonical(relation, id, trust)));
    for (const auto &member : group->members) cache.emplace(member, group);
    return *cache.at(std::string(id));
}

bool HistoryCountGraph::trusted(std::string_view origin)
{
    if (trust.scope == AssertionTrust::Scope::All) return true;
    if (trust.scope == AssertionTrust::Scope::Selected)
        return std::ranges::find(trust.origins, origin) != trust.origins.end();
    if (const auto found = origins.find(origin); found != origins.end()) return found->second;
    const auto &sql = PairProtocol::sql(core);
    Query grant(sql, R"(SELECT 1 FROM identity i JOIN principal_trust t ON t.origin_rid=i.rid
        WHERE i.public_id=?1 LIMIT 1)", origin);
    return origins.emplace(origin, grant.next()).first->second;
}

const Play *HistoryCountGraph::play(std::string_view id)
{
    auto [it, fresh] = plays.try_emplace(std::string(id));
    if (fresh) {
        checkCancelled(cancelled);
        Query row(db, R"(SELECT l.rid,l.history_rid,h.listener_id,l.recording_id FROM history_identity i
            JOIN history_listen l USING(rid) LEFT JOIN history_lineage h ON h.rid=l.history_rid WHERE i.public_id=?1)", id);
        if (row.next())
            it->second = Play{row.integer(0), row.integer(1), std::string(id),
                std::string(row.text(2)), std::string(row.text(3))};
    }
    return it->second ? &*it->second : nullptr;
}

std::string HistoryCountGraph::scope(const Play &entry)
{
    return entry.listener.empty() ? std::string{} : aliases(AliasRelation::SameListener, entry.listener).canonical;
}

std::vector<HistoryCountGraph::Revision> HistoryCountGraph::revisions(RowId key)
{
    std::vector<Revision> result;
    Query rows(db, R"(SELECT v.rid,r.body FROM history_revision v JOIN history_record r USING(rid) WHERE v.k=?1)", key);
    while (rows.next()) {
        checkCancelled(cancelled);
        const auto body = decodeRecord(rows.bytes(1), CatalogueBatch::maxRecordBytes * 4);
        const auto origin = textMember(body, "origin");
        if (!trusted(origin)) continue;
        const auto edit = textMember(body, "edit");
        const auto *value = member(body, "value");
        result.push_back({rows.integer(0), std::string(textMember(body, "id")), std::string(origin),
            std::string(textMember(body, "state")), std::string(edit), std::string(textMember(body, "rule")),
            ViewTime::read(member(body, "at")),
            value && !edit.empty() && !marked(value) ? std::optional(valueDigest(*value)) : std::nullopt});
    }
    return result;
}

std::vector<std::pair<RowId, RowId>> HistoryCountGraph::parents(RowId key)
{
    std::vector<std::pair<RowId, RowId>> result;
    Query rows(db, "SELECT child,parent FROM history_parent WHERE k=?1 AND disposition=1", key);
    while (rows.next()) {
        checkCancelled(cancelled);
        result.emplace_back(rows.integer(0), rows.integer(1));
    }
    return result;
}

std::vector<HistoryCountGraph::Revision> HistoryCountGraph::heads(RowId key)
{
    auto admitted = revisions(key);
    std::set<RowId> active, retired;
    for (const auto &rev : admitted) active.insert(rev.row);
    for (const auto &[child, parent] : parents(key))
        if (active.contains(child)) retired.insert(parent);
    std::erase_if(admitted, [&](const Revision &rev) { return retired.contains(rev.row); });
    return admitted;
}

HistoryCountGraph::Link &HistoryCountGraph::link(RowId key, std::string_view from, std::string_view relation,
    std::string_view to)
{
    if (const auto found = links.find(key); found != links.end()) return found->second;
    LinkStates states;
    std::string rule;
    for (const auto &head : heads(key)) {
        states.add(head.state);
        combineRule(rule, head.rule.empty() ? "undeclared" : head.rule);
    }
    const auto state = states.summary();
    std::optional<CountInertReason> inert;
    if (state.state == LinkState::Conflicted) inert = CountInertReason::Conflicted;
    if (relation == "same-listen" && state.state == LinkState::Accepted) {
        const auto *a = play(from);
        const auto *b = play(to);
        if (!a || !b || a->listener.empty() || b->listener.empty()) inert = CountInertReason::UnknownScope;
        else if (scope(*a) != scope(*b)) inert = CountInertReason::CrossListener;
    }
    return links.emplace(key, Link{{std::string(from), std::string(relation), EntityTarget{std::string(to)}},
        state, std::move(rule), inert}).first->second;
}

std::vector<RowId> HistoryCountGraph::playLinks(std::string_view id)
{
    Query rows(db, R"(SELECT k,first,third FROM history_assertion_key
        WHERE kind='link' AND first=?1 AND second='same-listen' UNION
        SELECT k,first,third FROM history_assertion_key WHERE kind='link' AND second='same-listen' AND third=?1)", id);
    std::vector<RowId> result;
    while (rows.next()) {
        const auto key = rows.integer(0);
        link(key, rows.text(1), "same-listen", rows.text(2));
        result.push_back(key);
    }
    return result;
}

const std::vector<std::string> &HistoryCountGraph::members(const Play &seed)
{
    if (const auto found = components.find(seed.id); found != components.end()) return *found->second;
    std::set<std::string> connected{seed.id};
    std::set<RowId> touched;
    std::vector<std::string> pending{seed.id};
    while (!pending.empty()) {
        checkCancelled(cancelled);
        auto focus = std::move(pending.back());
        pending.pop_back();
        for (const auto key : playLinks(focus)) {
            if (!touched.insert(key).second) continue;
            const auto &edge = links.at(key);
            if (edge.state.state != LinkState::Accepted || edge.inert) continue;
            const auto &to = std::get<EntityTarget>(edge.key.to).id;
            const auto &other = edge.key.from == focus ? to : edge.key.from;
            if (connected.insert(other).second) pending.push_back(other);
        }
    }
    const auto internal = [&](const Link &edge) {
        return connected.contains(edge.key.from) && connected.contains(std::get<EntityTarget>(edge.key.to).id);
    };
    const bool contradicted = std::ranges::any_of(touched, [&](RowId key) {
        const auto &edge = links.at(key);
        return edge.state.negative && internal(edge);
    });
    auto group = std::make_shared<std::vector<std::string>>(connected.begin(), connected.end());
    for (const auto &id : connected) neighbourhoods.emplace(id, group);
    if (contradicted) {
        for (const auto key : touched) {
            auto &edge = links.at(key);
            if (!internal(edge)) continue;
            if (edge.state.negative) edge.inert = CountInertReason::Negative;
            else if (edge.state.state == LinkState::Accepted) edge.inert = CountInertReason::Contradicted;
        }
        for (const auto &id : connected)
            components.emplace(id, std::make_shared<std::vector<std::string>>(1, id));
    } else {
        for (const auto &id : connected) components.emplace(id, group);
    }
    return *components.at(seed.id);
}

const std::vector<std::string> &HistoryCountGraph::neighbourhood(const Play &entry)
{
    (void) members(entry);
    return *neighbourhoods.at(entry.id);
}

RecordingBinding HistoryCountGraph::entry(const Play &held, ListenBinding *detail)
{
    const auto canonical = [&](std::string_view id) -> std::string_view {
        return id.empty() ? id : aliases(AliasRelation::SameAs, id).canonical;
    };
    const auto witness = canonical(held.recording);
    std::set<std::string> targets;
    bool negative = false, ambiguous = false;
    Query rows(db, R"(SELECT k,third FROM history_assertion_key
        WHERE kind='link' AND first=?1 AND second='listen-of')", held.id);
    while (rows.next()) {
        const auto &edge = link(rows.integer(0), held.id, "listen-of", rows.text(1));
        const auto target = canonical(rows.text(1));
        negative |= witness == target && edge.state.negative;
        if (edge.state.state == LinkState::Accepted || edge.state.state == LinkState::Conflicted)
            targets.emplace(target);
        ambiguous |= edge.state.state == LinkState::Conflicted;
    }
    if (!targets.empty()) {
        auto result = bindingFor(targets, ambiguous || targets.size() > 1);
        if (detail && result.state == BindingState::Bound) detail->basis = BindingBasis::Link;
        if (detail && result.state == BindingState::Ambiguous && targets.size() == 1)
            detail->reason = BindingReason::ConflictedLink;
        return result;
    }
    if (!witness.empty() && !negative) {
        if (detail) detail->basis = BindingBasis::Witness;
        return {BindingState::Bound, held.recording, {std::string(witness)}};
    }
    if (detail) {
        detail->reason = negative ? BindingReason::WitnessRejected : BindingReason::NoClaim;
        if (!negative) {
            const auto body = findHistory(db, held.id);
            if (body && marked(member(decodeRecord(body->body, CatalogueBatch::maxRecordBytes * 4), "recording")))
                detail->reason = BindingReason::WitnessWithheld;
        }
    }
    return {};
}

ListenBinding HistoryCountGraph::binding(const Play &held)
{
    ListenBinding result;
    result.entry = entry(held, &result);
    if (trust.scope == AssertionTrust::Scope::Installation) {
        Query projected(db, R"(SELECT c.root,c.ambiguous FROM history_count_member m
            JOIN history_count_component c USING(root) WHERE m.rid=?1)", held.rid);
        if (projected.next()) {
            Query members(db, R"(SELECT l.public_id FROM history_count_member m JOIN history_listen l USING(rid)
                WHERE m.root=?1 ORDER BY l.public_id)", projected.integer(0));
            while (members.next()) {
                checkCancelled(cancelled);
                result.members.emplace_back(members.text(0));
            }
            Query rows(db, "SELECT recording FROM history_count_target WHERE root=?1", projected.integer(0));
            std::set<std::string> targets;
            while (rows.next()) targets.emplace(rows.text(0));
            result.component = bindingFor(targets, projected.integer(1) != 0);
            return result;
        }
    }
    result.members = members(held);
    std::set<std::string> targets;
    bool ambiguous = false;
    for (const auto &id : result.members) {
        const auto decision = id == held.id ? result.entry : entry(*play(id));
        targets.insert(decision.targets.begin(), decision.targets.end());
        ambiguous |= decision.state == BindingState::Ambiguous;
    }
    result.component = bindingFor(targets, ambiguous || targets.size() > 1);
    return result;
}

unsigned HistoryCountGraph::qualification(const Play &held, std::string_view policy)
{
    unsigned result = 0;
    Query rows(db, R"(SELECT r.body FROM history_evidence e JOIN history_record r USING(rid)
        WHERE e.subject_rid=?1 AND e.kind='qualified/1')", held.rid);
    while (rows.next()) {
        checkCancelled(cancelled);
        const auto body = decodeRecord(rows.bytes(0), CatalogueBatch::maxRecordBytes * 4);
        const auto *value = member(body, "value");
        const auto *answer = get<bool>(member(value, "qualified"));
        if (answer && text(member(value, "policy")) == policy && trusted(textMember(body, "origin")))
            result |= *answer ? 1U : 2U;
    }
    return result;
}

bool HistoryCountGraph::coherent(std::string_view edit)
{
    if (const auto found = edits.find(edit); found != edits.end()) return found->second;
    std::optional<std::tuple<std::string, ViewTime, std::string, std::string>> signature;
    std::optional<Digest> digest;
    std::set<AnnotationKey> keys;
    bool valid = true;
    const auto inspect = [&](Query &rows) {
        while (valid && rows.next()) {
            checkCancelled(cancelled);
            const auto body = decodeRecord(rows.bytes(0), CatalogueBatch::maxRecordBytes * 4);
            const auto origin = textMember(body, "origin");
            if (textMember(body, "edit") != edit || !trusted(origin)) continue;
            const auto kind = textMember(body, "kind");
            const auto provenance = std::tuple(std::string(origin), ViewTime::read(member(body, "at")),
                std::string(kind), std::string(textMember(body, "state")));
            valid = (!signature || provenance == *signature) && keys.insert({
                std::string(textMember(body, "listener")), std::string(textMember(body, "subject")), std::string(kind)}).second;
            signature = provenance;
            if (const auto *value = member(body, "value"); value && !marked(value)) {
                const auto next = valueDigest(*value);
                valid &= !digest || next == *digest;
                digest = next;
            }
        }
    };
    Query history(db, R"(SELECT r.body FROM history_count_edit e JOIN history_record r USING(rid) WHERE e.edit=?1)", edit);
    inspect(history);
    Query catalogue(PairProtocol::sql(core), R"(SELECT r.body FROM identity i JOIN annotation a ON a.edit_rid=i.rid
        JOIN record r ON r.rid=a.rid WHERE i.public_id=?1)", edit);
    inspect(catalogue);
    return edits.emplace(edit, valid).first->second;
}

Exclusion HistoryCountGraph::excluded(const PlayComponent &component)
{
    std::vector<Revision> assertions;
    std::vector<std::pair<RowId, RowId>> arcs;
    const auto owner = scope(*component.members.front());
    for (const auto *held : component.members) {
        Query keys(db, R"(SELECT k,first FROM history_assertion_key
            WHERE kind='annotation' AND second=?1 AND third='excluded/1')", held->id);
        while (keys.next()) {
            if (aliases(AliasRelation::SameListener, keys.text(1)).canonical != owner) continue;
            assertions.append_range(revisions(keys.integer(0)));
            arcs.append_range(parents(keys.integer(0)));
        }
    }
    if (assertions.empty()) return Exclusion::None;

    std::map<std::string_view, std::size_t> nodes;
    std::map<RowId, std::size_t> nodeOf;
    for (const auto &revision : assertions) {
        const auto &act = !revision.edit.empty() && coherent(revision.edit) ? revision.edit : revision.id;
        nodeOf.emplace(revision.row, nodes.try_emplace(act, nodes.size()).first->second);
    }
    std::vector<ClaimArc> edges;
    std::set<RowId> retired;
    for (const auto &[child, parent] : arcs) {
        const auto a = nodeOf.find(child), b = nodeOf.find(parent);
        if (a == nodeOf.end() || b == nodeOf.end()) continue;
        retired.insert(parent);
        if (a->second != b->second) edges.push_back({a->second, b->second});
    }
    std::ranges::sort(edges);
    const auto unique = std::ranges::unique(edges);
    edges.erase(unique.begin(), unique.end());
    const auto stronglyConnected = claimComponents(nodes.size(), edges, std::pmr::get_default_resource(),
        [&] { checkCancelled(cancelled); });
    std::set<std::size_t> retiredActs;
    for (const auto &[from, to] : edges)
        if (stronglyConnected[from] != stronglyConnected[to]) retiredActs.insert(to);
    bool set = false, clear = false;
    for (const auto &revision : assertions) {
        if (retired.contains(revision.row) || retiredActs.contains(nodeOf.at(revision.row))) continue;
        set |= revision.state == "set";
        clear |= revision.state == "cleared";
    }
    if (!set) return Exclusion::None;
    return clear ? Exclusion::Conflict : Exclusion::Excluded;
}

PlayComponent HistoryCountGraph::component(const Play &seed, std::string_view policy)
{
    PlayComponent result;
    const auto &group = members(seed);
    for (const auto &id : group) {
        const auto &held = *play(id);
        result.members.push_back(&held);
        if (policy != "none") result.qualification |= qualification(held, policy);
        auto decision = entry(held);
        result.targets.insert(decision.targets.begin(), decision.targets.end());
        result.ambiguous |= decision.state == BindingState::Ambiguous;
        if (group.size() > 1) {
            for (const auto key : playLinks(id)) {
                const auto &edge = links.at(key);
                if (!edge.inert && edge.state.state == LinkState::Accepted)
                    combineRule(result.rule, edge.rule);
            }
        }
    }
    result.ambiguous |= result.targets.size() > 1;
    result.exclusion = excluded(result);
    return result;
}

std::vector<std::string> HistoryCountGraph::seeds(bool qualifications)
{
    std::vector<std::string> result;
    constexpr auto keys = R"(SELECT first FROM history_assertion_key WHERE kind='link' AND second IN ('same-listen','listen-of')
        UNION SELECT third FROM history_assertion_key WHERE kind='link' AND second='same-listen'
        UNION SELECT second FROM history_assertion_key WHERE kind='annotation' AND third='excluded/1')";
    constexpr auto evidence = R"( UNION SELECT i.public_id FROM history_evidence e JOIN history_identity i ON i.rid=e.subject_rid
        WHERE e.kind='qualified/1')";
    Query rows(db, std::string(keys) + (qualifications ? evidence : ""));
    while (rows.next()) {
        checkCancelled(cancelled);
        result.emplace_back(rows.text(0));
    }
    return result;
}

std::vector<std::string> HistoryCountGraph::seeds(const AliasGroup &owner, bool qualifications)
{
    std::set<std::string> result;
    for (const auto &id : seeds(qualifications)) {
        const auto *held = play(id);
        if (held && !held->listener.empty() && scope(*held) == owner.canonical) result.insert(id);
    }
    return {result.begin(), result.end()};
}

std::vector<RowId> HistoryCountGraph::scopeLinks(const AliasGroup &owner)
{
    std::set<RowId> result;
    for (const auto &id : seeds(owner, false)) {
        (void) members(*play(id));
        result.insert_range(playLinks(id));
    }
    return {result.begin(), result.end()};
}

void HistoryCountGraph::saveLinks()
{
    for (const auto &[key, edge] : links) {
        if (edge.key.relation != "same-listen") continue;
        const auto *from = play(edge.key.from), *to = play(std::get<EntityTarget>(edge.key.to).id);
        const auto reason = edge.inert ? std::optional(static_cast<RowId>(*edge.inert)) : std::nullopt;
        write(db, R"(INSERT INTO history_count_link VALUES(?1,?2,?3,?4,?5)
            ON CONFLICT(k) DO UPDATE SET state=excluded.state,reason=excluded.reason,
                first_listener=excluded.first_listener,third_listener=excluded.third_listener)", key,
            static_cast<RowId>(edge.state.state), reason, from ? scope(*from) : "", to ? scope(*to) : "");
    }
}

void HistoryCountGraph::diagnostics(const AliasGroup &owner, std::string_view listener,
    const std::set<std::string> &counted, ListenCount &result)
{
    std::set<std::string> touching;
    const auto observe = [&](const LinkKey &key, const std::optional<CountInertReason> &inert, LinkState state,
        std::string_view first, std::string_view second) {
        if (inert) result.inertLinks.push_back({key, *inert});
        if (state != LinkState::Candidate || first.empty() || second.empty() || first == second ||
            !counted.contains(std::string(first)) || !counted.contains(std::string(second))) return;
        ++result.candidateEdges;
        touching.emplace(first);
        touching.emplace(second);
    };
    if (trust.scope == AssertionTrust::Scope::Installation) {
        Query rows(db, R"(WITH scope(k) AS (
            SELECT k FROM history_count_link WHERE first_listener=?1 UNION
            SELECT k FROM history_count_link WHERE third_listener=?1
        )
        SELECT k.first,k.third,e.state,e.reason,a.public_id,b.public_id FROM scope
            JOIN history_count_link e USING(k) JOIN history_assertion_key k USING(k)
            LEFT JOIN history_identity ia ON ia.public_id=k.first
            LEFT JOIN history_count_member ma ON ma.rid=ia.rid
            LEFT JOIN history_listen a ON a.rid=ma.root
            LEFT JOIN history_identity ib ON ib.public_id=k.third
            LEFT JOIN history_count_member mb ON mb.rid=ib.rid
            LEFT JOIN history_listen b ON b.rid=mb.root
            WHERE e.reason IS NOT NULL OR e.state=?2)", owner.canonical, static_cast<RowId>(LinkState::Candidate));
        while (rows.next()) {
            checkCancelled(cancelled);
            observe({std::string(rows.text(0)), "same-listen", EntityTarget{std::string(rows.text(1))}},
                rows.null(3) ? std::nullopt : std::optional(static_cast<CountInertReason>(rows.integer(3))),
                static_cast<LinkState>(rows.integer(2)), rows.text(4), rows.text(5));
        }
    } else {
        for (const auto key : scopeLinks(owner)) {
            const auto &edge = links.at(key);
            const auto *a = play(edge.key.from), *b = play(std::get<EntityTarget>(edge.key.to).id);
            observe(edge.key, edge.inert, edge.state.state, a ? members(*a).front() : "", b ? members(*b).front() : "");
        }
    }
    result.candidateComponents = touching.size();

    std::set<std::string> relevant(owner.members.begin(), owner.members.end());
    relevant.emplace(listener);
    for (const auto &[key, reason] : owner.inert) {
        const auto to = std::get<EntityTarget>(key.to).id;
        if (reason == AliasInertReason::Negative || reason == AliasInertReason::Contradicted) {
            relevant.insert(key.from);
            relevant.insert(to);
        }
        if (reason != AliasInertReason::NoCanonical)
            result.inertLinks.push_back({key, reason == AliasInertReason::Negative ? CountInertReason::Negative
                : reason == AliasInertReason::Conflicted ? CountInertReason::Conflicted : CountInertReason::Contradicted});
    }
    const auto &sql = PairProtocol::sql(core);
    for (const auto &id : relevant) {
        checkCancelled(cancelled);
        Query rows(sql, R"(SELECT k.k FROM identity i JOIN link_key k ON k.from_rid=i.rid
            WHERE i.public_id=?1 AND k.relation='same-listener' UNION
            SELECT k.k FROM identity i JOIN link_key k ON k.to_rid=i.rid WHERE i.public_id=?1 AND k.relation='same-listener')", id);
        GraphBudget budget(cancelled);
        while (rows.next()) {
            budget.step();
            auto key = publicLinkKey(sql, rows.integer(0), budget);
            if (checkedResult(core.linkHeads(key, trust)).state == LinkState::Conflicted &&
                std::ranges::none_of(result.inertLinks, [&](const auto &known) { return known.key == key; }))
                result.inertLinks.push_back({std::move(key), CountInertReason::Conflicted});
        }
    }
    std::ranges::sort(result.inertLinks);
}

}
