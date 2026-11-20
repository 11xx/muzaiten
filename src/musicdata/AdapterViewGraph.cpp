#include "AdapterViewGraph.h"

#include "AdapterIndex.h"
#include "TransformRecords.h"
#include "TypeId.h"

#include <algorithm>
#include <limits>
#include <ranges>
#include <tuple>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;

std::optional<HoldingRole> scanRole(RecordKind kind)
{
    switch (kind) {
    case Link: return HoldingRole::LinkRevision;
    case Annotation: return HoldingRole::AnnotationOf;
    case History: return HoldingRole::OwnedHistory;
    case Listen: return HoldingRole::ListenIn;
    default: return std::nullopt;
    }
}

ViewLink linkState(std::span<const std::size_t> heads, const auto &revision)
{
    bool accepted = false, rejected = false, candidate = false, other = false;
    for (const auto index : heads) {
        const auto state = revision(index).state;
        accepted |= state == "accepted";
        other |= state != "accepted";
        rejected |= state == "rejected";
        candidate |= state == "candidate";
    }
    if (accepted)
        return {other ? LinkState::Conflicted : LinkState::Accepted, rejected};
    if (rejected)
        return {LinkState::Rejected, true};
    return {candidate ? LinkState::Candidate : LinkState::Inactive, false};
}

class DisjointAliases {
public:
    explicit DisjointAliases(std::pmr::memory_resource *memory) : nodes(memory) {}

    std::string_view root(std::string_view id)
    {
        auto current = id;
        for (;;) {
            auto &node = nodes.try_emplace(current, Node{current, 0}).first->second;
            if (node.parent == current)
                return current;
            node.parent = nodes.at(node.parent).parent;
            current = node.parent;
        }
    }

    void join(std::string_view one, std::string_view two)
    {
        one = root(one);
        two = root(two);
        if (one == two)
            return;
        auto *parent = &nodes.at(one);
        auto *child = &nodes.at(two);
        if (parent->rank < child->rank) {
            std::swap(one, two);
            std::swap(parent, child);
        }
        child->parent = one;
        parent->rank += parent->rank == child->rank;
    }

    auto begin() const { return nodes.begin(); }
    auto end() const { return nodes.end(); }

private:
    struct Node { std::string_view parent; unsigned rank; };
    std::pmr::map<std::string_view, Node> nodes;
};

}

AssertionKey concreteAssertionKey(RecordKind kind, const Value &body)
{
    if (kind == Link)
        return {kind, {textMember(body, "from"), textMember(body, "relation"), textMember(body, "to")}};
    return {kind, {textMember(body, "listener"), textMember(body, "subject"), textMember(body, "kind")}};
}

ViewTime ViewTime::read(const Value *value)
{
    if (const auto *unsignedTime = get<std::uint64_t>(value))
        return {true, *unsignedTime};
    if (const auto *negativeTime = get<Negative>(value))
        return {false, ~negativeTime->argument};
    throw CodecError("VIEW-TIME");
}

ViewHoldings::ViewHoldings(AdapterDatabase &database, TransformContext &owner)
    : db(database), context(owner), version(db.schemaVersion()), byId(db, "SELECT raw FROM holdings WHERE key=?1"),
      extension(db, "SELECT 1 FROM identities i JOIN holdings h ON h.key=i.id WHERE i.id=?1 AND i.kind='ext'"),
      trackOwner(db, "SELECT owner FROM identities WHERE id=?1 AND kind='track'")
{
}

std::optional<std::pair<RecordKind, Value>> ViewHoldings::find(std::string_view id)
{
    context.checkpoint();
    byId.bind(1, id);
    std::optional<std::pair<RecordKind, Value>> result;
    if (byId.next())
        result = decodeNamed(byId.bytes(0), context);
    byId.reset();
    return result;
}

std::optional<Value> ViewHoldings::findEntity(std::string_view id, bool acceptedTrackObservations)
{
    const auto type = prefix(id);
    if (type != "track") {
        auto held = find(id);
        if (held && recordName(held->first) == type)
            return std::move(held->second);
        return std::nullopt;
    }
    trackOwner.bind(1, id);
    const auto owner = trackOwner.next() ? std::string(trackOwner.text(0)) : std::string{};
    trackOwner.reset();
    auto release = owner.empty() ? std::nullopt : find(owner);
    if (!release || release->first != Release)
        return std::nullopt;
    const auto findTrack = [&](Value &body) -> std::optional<Value> {
        const auto array = [](Value *node) { return node ? std::get_if<Value::Array>(&node->data) : nullptr; };
        if (auto *media = array(editMember(body, "media"))) {
            for (auto &medium : *media) {
                if (auto *tracks = array(editMember(medium, "tracks"))) {
                    for (auto &track : *tracks) {
                        context.checkpoint();
                        if (textMember(track, "id") == id)
                            return std::move(track);
                    }
                }
            }
        }
        return std::nullopt;
    };
    auto track = findTrack(release->second);
    if (track || !acceptedTrackObservations)
        return track;

    AdapterQuery sources(db, "SELECT s.raw FROM source_records s JOIN documents d ON d.number=s.document "
        "WHERE s.kind=4 AND s.id=?1 AND d.proposal=0 ORDER BY s.document");
    sources.bind(1, owner);
    auto remaining = context.options.reader.structure.decodedBudget.value_or(std::numeric_limits<std::uint64_t>::max());
    while (sources.next()) {
        context.checkpoint();
        const auto raw = sources.bytes(0);
        requireRule(raw.size() <= remaining, "RESOURCE-REFUSED");
        remaining -= raw.size();
        auto [kind, body] = decodeNamed(raw, context);
        requireRule(kind == Release && textMember(body, "id") == owner, "ADAPTER-STATE");
        if ((track = findTrack(body)))
            return track;
    }
    return std::nullopt;
}

void ViewHoldings::scanAnchor(RecordKind kind, std::string_view anchor,
    const std::function<void(const Value &)> &visit)
{
    requireRule(indexed(), "ADAPTER-STATE");
    const auto role = kind == Link ? std::optional(HoldingRole::ContextDependent)
        : kind == Evidence ? std::optional(HoldingRole::SelectedDependent) : scanRole(kind);
    requireRule(role.has_value(), "ADAPTER-STATE");
    AdapterQuery rows(db, "SELECT h.raw FROM holding_index x JOIN identities i ON i.id=x.key "
        "JOIN holdings h ON h.key=x.key WHERE x.role=?1 AND x.anchor=?2 AND i.kind=?3");
    rows.bind(1, static_cast<sqlite3_int64>(*role));
    rows.bind(2, anchor);
    rows.bind(3, recordName(kind));
    while (rows.next()) {
        context.checkpoint();
        const auto [storedKind, body] = decodeNamed(rows.bytes(0), context);
        requireRule(storedKind == kind, "ADAPTER-STATE");
        visit(body);
    }
}

bool ViewHoldings::isHeldExtension(std::string_view id)
{
    extension.bind(1, id);
    const auto found = extension.next();
    extension.reset();
    return found;
}

void ViewHoldings::scan(RecordKind kind, const std::function<void(const Value &)> &visit,
    const AssertionKey *key)
{
    const auto role = version > 1 ? scanRole(kind) : std::nullopt;
    const auto sql = !role
        ? "SELECT h.raw FROM identities i JOIN holdings h ON h.key=i.id WHERE i.kind=?1"
        : key ? "SELECT h.raw FROM holding_index i JOIN holdings h USING(key) WHERE i.role=?1 AND i.anchor=?2"
              : "SELECT h.raw FROM holding_index i JOIN holdings h USING(key) WHERE i.role=?1";
    AdapterQuery rows(db, sql);
    if (!role) {
        rows.bind(1, recordName(kind));
    } else {
        rows.bind(1, static_cast<sqlite3_int64>(*role));
        if (key && kind == Link) {
            const auto &[from, relation, to] = key->fields;
            rows.bind(2, linkKey(from, relation, to));
        } else if (key) {
            rows.bind(2, key->fields[0]);
        }
    }
    while (rows.next()) {
        context.checkpoint();
        const auto [storedKind, body] = decodeNamed(rows.bytes(0), context);
        requireRule(storedKind == kind, "ADAPTER-STATE");
        if (!key || concreteAssertionKey(kind, body) == *key)
            visit(body);
    }
}

ViewAliases::ViewAliases(std::pmr::memory_resource *memory)
    : roots(memory), canonical(memory), dissolved(memory), members(memory)
{
}

std::string_view ViewAliases::canon(std::string_view id) const
{
    if (const auto root = roots.find(id); root != roots.end()) {
        if (const auto representative = canonical.find(root->second); representative != canonical.end())
            return representative->second;
    }
    return id;
}

std::span<const std::string_view> ViewAliases::component(std::string_view id) const
{
    if (const auto root = roots.find(id); root != roots.end() && !dissolved.contains(root->second))
        return members.at(root->second);
    return {};
}

std::span<const std::string_view> ViewAliases::beforeDissolution(std::string_view id) const
{
    if (const auto root = roots.find(id); root != roots.end())
        return members.at(root->second);
    return {};
}

bool ViewAliases::connectedBeforeDissolution(std::string_view a, std::string_view b) const
{
    const auto first = roots.find(a), second = roots.find(b);
    return first != roots.end() && second != roots.end() && first->second == second->second;
}

std::string_view ViewAliases::dissolution(std::string_view a, std::string_view b) const
{
    if (connectedBeforeDissolution(a, b)) {
        if (const auto reason = dissolved.find(roots.at(a)); reason != dissolved.end())
            return reason->second;
    }
    return {};
}

AdapterViewGraph::AdapterViewGraph(ViewHoldings &store, TransformContext &owner, const ViewTrust &policy)
    : holdings(store), context(owner), memory(&owner.memory), trust(policy),
      strings(memory), byId(memory), revisions(memory), namedParents(memory), effective(memory), diagnosticRows(memory),
      keys(memory), linksByRelation(memory), annotationsBySubject(memory), coherentEdits(memory),
      histories(memory), listens(memory)
{
}

std::string_view AdapterViewGraph::retain(std::string_view id)
{
    const auto it = strings.find(id);
    return it != strings.end() ? std::string_view(*it) : std::string_view(*strings.emplace(id).first);
}

void AdapterViewGraph::addRevision(RecordKind kind, const Value &body)
{
    auto key = concreteAssertionKey(kind, body);
    for (auto &field : key.fields)
        field = retain(field);
    const auto id = retain(textMember(body, "id"));
    const auto edit = retain(textMember(body, "edit"));
    const auto *value = member(body, "value");
    const bool withheld = marked(value);
    const auto *score = get<std::uint64_t>(value);
    const auto index = revisions.size();
    revisions.push_back({key, id, retain(textMember(body, "origin")), retain(textMember(body, "state")), edit,
        retain(textMember(body, "private_derived")), retain(textMember(body, "rule")),
        ViewTime::read(member(body, "at")), privateDerived(body),
        withheld, value && !edit.empty() && !withheld ? std::optional(valueDigest(*value)) : std::nullopt,
        score ? std::optional(*score) : std::nullopt});
    requireRule(byId.emplace(id, index).second, "ADAPTER-STATE");
    keys.try_emplace(key, memory).first->second.revisions.push_back(index);
    for (const auto &parent : items(member(body, "supersedes")))
        namedParents.emplace_back(index, retain(asText(parent)));
}

void AdapterViewGraph::loadAssertions(RecordKind kind, const AssertionKey *selection)
{
    holdings.scan(kind, [&](const Value &body) { addRevision(kind, body); }, selection);
}

void AdapterViewGraph::loadCatalogueComponent(std::string_view subject)
{
    if (!holdings.indexed()) {
        loadAssertions(Link);
        return;
    }
    std::pmr::set<std::string_view> visited({subject}, memory);
    ViewIds pending({subject}, memory);
    while (!pending.empty()) {
        const auto anchor = pending.back();
        pending.pop_back();
        holdings.scanAnchor(Link, anchor, [&](const Value &body) {
            if (byId.contains(textMember(body, "id")))
                return;
            const auto relation = textMember(body, "relation");
            const auto from = textMember(body, "from");
            if (relation == "same-as") {
                const auto to = textMember(body, "to");
                requireRule(from == anchor || to == anchor, "ADAPTER-STATE");
                const auto other = from == anchor ? to : from;
                if (!visited.contains(other)) {
                    const auto name = retain(other);
                    visited.emplace(name);
                    pending.push_back(name);
                }
            } else {
                requireRule(relation == "identified-by" && from == anchor, "ADAPTER-STATE");
            }
            addRevision(Link, body);
        });
    }
}

void AdapterViewGraph::rememberListen(std::string_view id, std::string_view history)
{
    listens.emplace(retain(id), retain(history));
}

void AdapterViewGraph::rememberHistory(std::string_view id, std::string_view listener)
{
    histories.emplace(retain(id), retain(listener));
}

bool AdapterViewGraph::less(std::size_t a, std::size_t b) const
{
    return std::tie(revision(a).at, revision(a).id) < std::tie(revision(b).at, revision(b).id);
}

void AdapterViewGraph::resolve(bool report)
{
    const auto diagnose = [&](const char *rule, std::size_t child, std::string_view parent) {
        if (report)
            diagnosticRows.push_back({rule, revision(child).id, parent});
    };
    std::pmr::vector<ClaimArc> edges(memory);
    for (const auto &[child, parent] : namedParents) {
        context.checkpoint();
        const auto found = byId.find(parent);
        if (found == byId.end())
            continue;
        if (revision(child).key != revision(found->second).key)
            diagnose("CLAIM-CROSS-KEY", child, parent);
        else
            edges.push_back({child, found->second});
    }
    std::ranges::sort(edges);
    const auto duplicate = std::ranges::unique(edges);
    edges.erase(duplicate.begin(), duplicate.end());
    const auto components = claimComponents(revisions.size(), edges, memory, [&] { context.checkpoint(); });
    std::pmr::vector<bool> retired(revisions.size(), false, memory);
    for (const auto [child, parent] : edges) {
        if (components[child] == components[parent]) {
            diagnose("CLAIM-CYCLE", child, revision(parent).id);
        } else {
            effective.push_back({child, parent});
            if (trust.admits(revision(child).origin))
                retired[parent] = true;
        }
    }
    for (auto &[key, state] : keys) {
        context.checkpoint();
        for (const auto index : state.revisions) {
            if (!retired[index] && trust.admits(revision(index).origin))
                state.heads.push_back(index);
        }
        std::ranges::sort(state.heads, [&](auto a, auto b) { return less(a, b); });
        if (key.record == Link) {
            state.link = linkState(state.heads, [&](auto index) -> const ViewRevision & { return revision(index); });
            linksByRelation.emplace(key.fields[1], &key);
        } else {
            annotationsBySubject.emplace(std::pair(key.fields[1], key.fields[2]), &key);
        }
    }
    collapseEdits(report);
    std::ranges::sort(diagnosticRows);
}

void AdapterViewGraph::collapseEdits(bool report)
{
    std::pmr::vector<const ViewRevision *> edits(memory);
    for (const auto &fact : revisions) {
        if (!fact.edit.empty() && trust.admits(fact.origin))
            edits.push_back(&fact);
    }
    std::ranges::sort(edits, [](const auto *a, const auto *b) {
        return std::tie(a->edit, a->key) < std::tie(b->edit, b->key);
    });
    for (auto first = edits.cbegin(); first != edits.cend();) {
        context.checkpoint();
        const auto end = std::ranges::find_if(first, edits.cend(), [&](const auto *r) {
            return r->edit != (*first)->edit;
        });
        const auto &reference = **first;
        const auto provenance = [](const ViewRevision &r) {
            return std::tie(r.origin, r.at, r.key.fields[2], r.state);
        };
        bool coherent = true;
        const ViewRevision *previous = nullptr;
        std::optional<Digest> value;
        for (const auto *entry : std::ranges::subrange(first, end)) {
            coherent &= provenance(*entry) == provenance(reference) && (!previous || entry->key != previous->key)
                && (!value || !entry->value || value == entry->value);
            if (entry->value)
                value = entry->value;
            previous = entry;
        }
        if (coherent) {
            coherentEdits.emplace(reference.edit);
        } else if (report) {
            for (const auto *entry : std::ranges::subrange(first, end))
                diagnosticRows.push_back({"CLAIM-EDIT-INCOHERENT", entry->id, entry->edit});
        }
        first = end;
    }
}

bool AdapterViewGraph::coherentEdit(std::string_view edit) const
{
    return coherentEdits.contains(edit);
}

std::span<const std::size_t> AdapterViewGraph::heads(const AssertionKey &key) const
{
    const auto found = keys.find(key);
    return found == keys.end() ? std::span<const std::size_t>{} : found->second.heads;
}

std::span<const std::size_t> AdapterViewGraph::keyedRevisions(const AssertionKey &key) const
{
    const auto found = keys.find(key);
    return found == keys.end() ? std::span<const std::size_t>{} : found->second.revisions;
}

ViewRevisions AdapterViewGraph::editRevisions(std::string_view edit) const
{
    ViewRevisions result(memory);
    for (std::size_t i = 0; i < revisions.size(); ++i) {
        context.checkpoint();
        if (revisions[i].key.record == Annotation && revisions[i].edit == edit)
            result.push_back(i);
    }
    return result;
}

std::pmr::set<std::string_view> AdapterViewGraph::pendingAnnotationParents() const
{
    std::pmr::set<std::string_view> result(memory);
    for (const auto &[child, parent] : namedParents) {
        context.checkpoint();
        if (revisions[child].key.record == Annotation && !byId.contains(parent))
            result.emplace(parent);
    }
    return result;
}

std::span<const ClaimArc> AdapterViewGraph::effectiveParents(std::size_t child) const
{
    return std::span(std::ranges::equal_range(effective, child, {}, &ClaimArc::from));
}

ViewLink AdapterViewGraph::link(const AssertionKey &key) const
{
    const auto found = keys.find(key);
    return found == keys.end() ? ViewLink{} : found->second.link;
}

std::string_view AdapterViewGraph::listenerOf(std::string_view listen)
{
    auto entry = listens.find(listen);
    if (entry == listens.end()) {
        const auto held = holdings.find(listen);
        rememberListen(listen, held && held->first == Listen ? textMember(held->second, "history") : "");
        entry = listens.find(listen);
    }
    if (entry->second.empty())
        return {};
    auto history = histories.find(entry->second);
    if (history == histories.end()) {
        const auto held = holdings.find(entry->second);
        rememberHistory(entry->second, held && held->first == History ? textMember(held->second, "listener") : "");
        history = histories.find(entry->second);
    }
    return history->second;
}

std::string_view AdapterViewGraph::listenScope(const AssertionKey &key)
{
    const auto a = listenerOf(key.fields[0]), b = listenerOf(key.fields[2]);
    if (a.empty() || b.empty())
        return "unknown-scope";
    const auto &owners = aliases("same-listener");
    if (owners.canon(a) != owners.canon(b))
        return "cross-listener";
    return {};
}

bool AdapterViewGraph::qualifiesAsAuthority(std::string_view id, const AssertionKey &key) const
{
    if (link(key).state != LinkState::Accepted
        || std::ranges::any_of(heads(key), [&](auto index) { return revision(index).privateDerived; }))
        return false;
    try {
        return TypeId::forAuthorityRecord(key.fields[2]).format() == id && !holdings.isHeldExtension(id);
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "IDENTIFIER-PROFILE")
            throw;
        return false;
    }
}

ViewAliases AdapterViewGraph::buildAliases(std::string_view relation)
{
    ViewAliases result(memory);
    const auto [begin, end] = links(relation);
    DisjointAliases forest(memory);
    std::pmr::set<std::string_view> excluded(memory), verified(memory);
    for (const auto &[name, ptr] : std::ranges::subrange(begin, end)) {
        context.checkpoint();
        const auto &key = *ptr;
        if (link(key).state != LinkState::Accepted || (relation == "same-listen" && !listenScope(key).empty()))
            continue;
        forest.join(key.fields[0], key.fields[2]);
        if (relation == "same-as") {
            for (const auto index : heads(key)) {
                const auto endpoint = revision(index).privateEndpoint;
                if (!endpoint.empty())
                    excluded.emplace(endpoint);
            }
        }
    }
    for (const auto &[id, node] : forest) {
        const auto root = forest.root(id);
        result.roots.emplace(id, root);
        result.members[root].push_back(id);
    }
    for (const auto &[name, ptr] : std::ranges::subrange(begin, end)) {
        const auto &[a, rel, b] = ptr->fields;
        if (link(*ptr).negative && result.connectedBeforeDissolution(a, b))
            result.dissolved.emplace(result.roots.at(a), "contradicted");
    }
    if (relation == "same-as") {
        const auto [first, last] = links("identified-by");
        for (const auto &[name, ptr] : std::ranges::subrange(first, last)) {
            const auto subject = ptr->fields[0];
            if (result.roots.contains(subject) && !excluded.contains(subject)
                && qualifiesAsAuthority(subject, *ptr))
                verified.emplace(subject);
        }
    }
    for (const auto &[root, members] : result.members) {
        context.checkpoint();
        if (result.dissolved.contains(root))
            continue;
        const auto eligible = std::ranges::find_if(members, [&](auto id) { return !excluded.contains(id); });
        if (eligible == members.end()) {
            result.dissolved.emplace(root, "no-canonical");
            continue;
        }
        const auto preferred = std::ranges::find_if(members, [&](auto id) { return verified.contains(id); });
        result.canonical.emplace(root, preferred != members.end() ? *preferred : *eligible);
    }
    return result;
}

const ViewAliases &AdapterViewGraph::aliases(std::string_view relation)
{
    auto &index = relation == "same-as" ? entities : relation == "same-listener" ? listeners : plays;
    if (!index)
        index.emplace(buildAliases(relation));
    return *index;
}

std::string_view subjectAliasRelation(std::string_view subject)
{
    const auto kind = prefix(subject);
    return kind == "listen" ? "same-listen" : kind == "listener" ? "same-listener" : "same-as";
}

const ViewAliases &AdapterViewGraph::subjectAliases(std::string_view subject)
{
    return aliases(subjectAliasRelation(subject));
}

std::string_view AdapterViewGraph::inertReason(const AssertionKey &key)
{
    const auto [a, relation, b] = key.fields;
    const auto &index = aliases(relation);
    const auto state = link(key);
    if (state.negative && index.connectedBeforeDissolution(a, b))
        return "negative";
    if (state.state == LinkState::Conflicted)
        return "conflicted";
    if (state.state != LinkState::Accepted)
        return {};
    if (relation == "same-listen") {
        if (const auto reason = listenScope(key); !reason.empty())
            return reason;
    }
    return index.dissolution(a, b);
}

bool AdapterViewGraph::linkEffective(const AssertionKey &key)
{
    return link(key).state == LinkState::Accepted
        && (!aliasRelation(key.fields[1]) || inertReason(key).empty());
}

std::size_t AdapterViewGraph::representative(const ViewRevisions &group) const
{
    return *std::ranges::max_element(group, [&](auto a, auto b) {
        return revision(a).withheld == revision(b).withheld ? less(a, b) : revision(a).withheld;
    });
}

std::pmr::vector<ViewRevisions> AdapterViewGraph::logicalHeads(const ViewRevisions &groupRevisions,
    const ViewRevisions &keyHeads) const
{
    std::pmr::map<std::string_view, std::size_t> nodes(memory);
    std::pmr::map<std::size_t, std::size_t> nodeOf(memory);
    for (const auto index : groupRevisions) {
        const auto &r = revision(index);
        const auto act = coherentEdit(r.edit) ? r.edit : r.id;
        nodeOf.emplace(index, nodes.try_emplace(act, nodes.size()).first->second);
    }
    std::pmr::vector<ClaimArc> edges(memory);
    for (const auto &[index, child] : nodeOf) {
        context.checkpoint();
        for (const auto edge : effectiveParents(index)) {
            const auto parent = nodeOf.find(edge.to);
            if (parent != nodeOf.end() && parent->second != child)
                edges.push_back({child, parent->second});
        }
    }
    std::ranges::sort(edges);
    const auto duplicate = std::ranges::unique(edges);
    edges.erase(duplicate.begin(), duplicate.end());
    const auto components = claimComponents(nodes.size(), edges, memory, [&] { context.checkpoint(); });
    std::pmr::vector<bool> retired(nodes.size(), false, memory);
    for (const auto [child, parent] : edges) {
        if (components[child] != components[parent])
            retired[parent] = true;
    }
    std::pmr::map<std::size_t, ViewRevisions> grouped(memory);
    for (const auto index : keyHeads) {
        const auto node = nodeOf.at(index);
        if (!retired[node])
            grouped[node].push_back(index);
    }
    std::pmr::vector<ViewRevisions> groups(memory);
    for (auto &[node, group] : grouped)
        groups.push_back(std::move(group));
    std::ranges::sort(groups, [&](const auto &a, const auto &b) { return less(a.back(), b.back()); });
    return groups;
}

}
