#include "domain/CoreViewsInternal.h"

#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <algorithm>
#include <tuple>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

constexpr std::string_view annotationRows = R"(SELECT a.rid,a.k,a.edit_rid, r.body,
    o.public_id,EXISTS(SELECT 1 FROM principal_trust t WHERE t.origin_rid=a.origin_rid)
    FROM annotation a JOIN record r ON r.rid=a.rid JOIN identity o ON o.rid=a.origin_rid WHERE )";

bool later(const AnnotationHead &a, const AnnotationHead &b)
{
    return std::tie(a.at, a.id) > std::tie(b.at, b.id);
}

bool betterRepresentative(const AnnotationHead &a, const AnnotationHead &b)
{
    const bool available = a.state != PersonalState::Withheld;
    const bool otherAvailable = b.state != PersonalState::Withheld;
    return available != otherAvailable ? available : later(a, b);
}

ActiveRating selectRating(const AnnotationView &view, const ActiveRatingPolicy &policy)
{
    std::map<std::string_view, const AnnotationHead *> heads;
    for (const auto &head : view.heads) heads.emplace(head.id, &head);

    std::vector<const AnnotationHead *> choices;
    for (const auto &group : view.logical)
        choices.push_back(heads.at(group.representative));
    if (choices.empty()) return {};

    const auto score = [](const AnnotationHead *head) -> std::optional<unsigned> {
        if (head->value) {
            if (const auto *number = get<std::uint64_t>(&*head->value)) return static_cast<unsigned>(*number);
        }
        return std::nullopt;
    };
    const auto selected = [&](const AnnotationHead *head, RatingReason reason) {
        return ActiveRating{head->state, score(head), head->id, reason, head->at.nonnegative ? head->at.order : 0};
    };
    const auto latest = [&] {
        return *std::ranges::max_element(choices, [](const auto *a, const auto *b) { return later(*b, *a); });
    };
    if (choices.size() == 1) return selected(choices.front(), RatingReason::Causal);
    if (!policy.origins.empty()) {
        std::map<std::string_view, std::size_t> ranks;
        for (const auto &origin : policy.origins) ranks.emplace(origin, ranks.size());
        const auto rank = [&](const AnnotationHead *head) {
            const auto found = ranks.find(head->origin);
            return found == ranks.end() ? ranks.size() : found->second;
        };
        const auto best = rank(*std::ranges::min_element(choices, {}, rank));
        std::erase_if(choices, [&](const auto *head) { return rank(head) != best; });
        if (choices.size() == 1) return selected(choices.front(), RatingReason::OriginPreference);
    }
    if (std::ranges::all_of(choices, [&](const auto *head) {
        const auto at = head->at;
        return at.nonnegative && at.order && (!policy.minAt || at >= *policy.minAt)
            && (!policy.maxAt || at <= *policy.maxAt);
    })) {
        const auto newest = latest()->at.order;
        std::erase_if(choices, [&](const auto *head) { return newest - head->at.order > policy.toleranceMs; });
        if (choices.size() == 1) return selected(choices.front(), RatingReason::Time);
    }
    const auto highest = score(*std::ranges::max_element(choices, {}, score));
    if (!highest) return selected(latest(), RatingReason::AllCleared);
    const auto numbers = std::ranges::count_if(choices, [&](const auto *head) { return score(head).has_value(); });
    std::erase_if(choices, [&](const auto *head) { return score(head) != highest; });
    return selected(latest(), choices.size() > 1 ? RatingReason::Id
        : numbers > 1 ? RatingReason::Highest : RatingReason::NumberOverClear);
}

}

struct CoreView::Revision {
    RowId key, edit;
    AnnotationHead head;
};

CoreView::Revision CoreView::annotation(Query &row)
{
    auto body = decode(row.bytes(3));
    const auto state = textMember(body, "state");
    const auto edit = textMember(body, "edit");
    auto *value = editMember(body, "value");
    const auto available = marked(value) ? PersonalState::Withheld : PersonalState::Set;
    return {row.integer(1), row.integer(2),
        {{std::string(textMember(body, "listener")), std::string(textMember(body, "subject")),
            std::string(textMember(body, "kind"))},
        std::string(textMember(body, "id")), std::string(textMember(body, "origin")),
        ViewTime::read(member(body, "at")), edit.empty() ? std::nullopt : std::optional(std::string(edit)),
        state == "set" ? available : state == "erased" ? PersonalState::Erased : PersonalState::Cleared,
        value ? std::optional(std::move(*value)) : std::nullopt}};
}

bool CoreView::coherent(RowId edit)
{
    if (!edit) return false;
    if (const auto found = coherentEdits.find(edit); found != coherentEdits.end())
        return found->second;

    std::set<RowId> keys;
    std::optional<std::tuple<std::string, ViewTime, std::string, PersonalState>> signature;
    std::optional<Bytes> concrete;
    Query rows(db, std::string(annotationRows) + "a.edit_rid=?1", edit);
    while (rows.next()) {
        budget.step();
        if (!admits(rows.text(4), rows.integer(5) != 0)) continue;
        const auto sibling = annotation(rows);
        const auto &r = sibling.head;
        const auto state = r.state == PersonalState::Withheld ? PersonalState::Set : r.state;
        const auto provenance = std::tuple(r.origin, r.at, r.key.kind, state);
        if (!keys.insert(sibling.key).second || (signature && *signature != provenance)) {
            coherentEdits.emplace(edit, false);
            return false;
        }
        signature = provenance;
        if (r.value && r.state != PersonalState::Withheld) {
            auto encoded = encodeRecord(*r.value);
            if (concrete && *concrete != encoded) {
                coherentEdits.emplace(edit, false);
                return false;
            }
            concrete = std::move(encoded);
        }
    }
    return coherentEdits.emplace(edit, signature.has_value()).first->second;
}

AnnotationView CoreView::annotations(std::string_view listener, std::string_view subject, std::string_view kind)
{
    checkIdentity(listener, "listener");
    checkCoreViewSubject(subject);
    if (kind.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Core annotation kind exceeds the byte limit");
    if (!isKindName(kind)) fail(CoreErrorCode::Rejected, "Invalid Core annotation kind");

    const auto &people = aliases(AliasRelation::SameListener, listener);
    const auto &subjects = aliases(AliasRelation::SameAs, subject);
    budget.bytes(people.canonical.size() + subjects.canonical.size());
    AnnotationView result;
    result.canonicalListener = people.canonical;
    result.canonicalSubject = subjects.canonical;
    if (trust.scope == AssertionTrust::Scope::Selected && trust.origins.empty()) return result;

    std::map<RowId, Revision> revisions;
    std::set<RowId> headRows;
    std::vector<std::pair<RowId, RowId>> parents;
    for (const auto &member : subjects.members) {
        budget.step();
        Query keys(db, R"(SELECT k.k,i.public_id FROM identity s CROSS JOIN annotation_key k
            JOIN identity i ON i.rid=k.listener_rid WHERE s.public_id=?1 AND k.subject_rid=s.rid AND k.kind=?2)",
            member, kind);
        while (keys.next()) {
            budget.step();
            const auto key = keys.integer(0);
            const auto &author = aliases(AliasRelation::SameListener, keys.text(1));
            const auto keyedHeads = heads(Annotation, key);
            if (keyedHeads.empty()) continue;
            if (author.canonical != people.canonical) {
                for (const auto &head : keyedHeads) {
                    Query row(db, std::string(annotationRows) + "a.rid=?1", head.row);
                    if (!row.next()) fail(CoreErrorCode::Storage, "Missing Core annotation");
                    budget.bytes(author.canonical.size());
                    result.foreign.push_back({author.canonical, annotation(row).head});
                }
                continue;
            }
            for (const auto &head : keyedHeads) headRows.insert(head.row);
            Query rows(db, std::string(annotationRows) + "a.k=?1", key);
            while (rows.next()) {
                budget.step();
                if (admits(rows.text(4), rows.integer(5) != 0))
                    revisions.emplace(rows.integer(0), annotation(rows));
            }
            Query edges(db, "SELECT child,parent FROM annotation_parent WHERE k=?1 AND disposition=1", key);
            while (edges.next()) {
                budget.step();
                parents.emplace_back(edges.integer(0), edges.integer(1));
            }
        }
    }

    std::map<std::pair<bool, RowId>, std::size_t> nodes;
    std::map<RowId, std::size_t> nodeOf;
    std::set<std::string> incoherent;
    for (const auto &[id, revision] : revisions) {
        budget.step();
        const bool edit = coherent(revision.edit);
        if (!edit && revision.head.edit) incoherent.insert(*revision.head.edit);
        const auto act = std::pair(edit, edit ? revision.edit : id);
        nodeOf.emplace(id, nodes.try_emplace(act, nodes.size()).first->second);
    }
    std::vector<ClaimArc> arcs;
    for (const auto &[child, parent] : parents) {
        budget.step();
        const auto c = nodeOf.find(child), p = nodeOf.find(parent);
        if (c != nodeOf.end() && p != nodeOf.end() && c->second != p->second)
            arcs.push_back({c->second, p->second});
    }
    std::ranges::sort(arcs);
    const auto duplicate = std::ranges::unique(arcs);
    arcs.erase(duplicate.begin(), duplicate.end());
    const auto components = claimComponents(nodes.size(), arcs, std::pmr::get_default_resource(),
        [&] { budget.step(); });
    std::vector<bool> retired(nodes.size(), false);
    for (const auto [child, parent] : arcs) {
        budget.step();
        if (components[child] != components[parent]) retired[parent] = true;
    }

    result.incoherentEdits.assign(incoherent.begin(), incoherent.end());
    std::vector<RowId> ordered(headRows.begin(), headRows.end());
    std::ranges::sort(ordered, [&](auto a, auto b) { return later(revisions.at(b).head, revisions.at(a).head); });
    std::map<std::size_t, std::vector<std::size_t>> grouped;
    for (const auto row : ordered) {
        budget.step();
        const auto node = nodeOf.at(row);
        auto &head = revisions.at(row).head;
        if (!retired[node]) {
            grouped[node].push_back(result.heads.size());
        } else {
            budget.bytes(head.id.size());
            result.logicallyRetired.push_back(head.id);
        }
        result.heads.push_back(std::move(head));
    }
    std::vector<std::vector<std::size_t>> logical;
    for (auto &[node, group] : grouped) logical.push_back(std::move(group));
    std::ranges::sort(logical, {}, [](const auto &group) { return group.back(); });
    const AnnotationHead *current = nullptr;
    for (const auto &group : logical) {
        const AnnotationHead *representative = nullptr;
        LogicalAnnotation entry;
        for (const auto index : group) {
            budget.step();
            const auto &head = result.heads[index];
            budget.bytes(head.id.size());
            entry.heads.push_back(head.id);
            if (!representative || betterRepresentative(head, *representative)) representative = &head;
        }
        budget.bytes(representative->id.size());
        entry.representative = representative->id;
        result.logical.push_back(std::move(entry));
        if (!current || later(*representative, *current)) current = representative;
    }
    if (current) result.current = current->id;
    std::ranges::sort(result.foreign, [](const auto &a, const auto &b) {
        return std::tie(a.head.key.listener, a.head.at, a.head.id) < std::tie(b.head.key.listener, b.head.at, b.head.id);
    });
    return result;
}

void checkRatingPolicy(const ActiveRatingPolicy &policy)
{
    if (policy.origins.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Core rating policy exceeds the origin limit");
    std::set<std::string_view> origins;
    for (const auto &origin : policy.origins) {
        checkIdentity(origin, "origin");
        if (!origins.insert(origin).second) fail(CoreErrorCode::Rejected, "Repeated Core rating origin preference");
    }
    if (policy.minAt && policy.maxAt && *policy.minAt > *policy.maxAt)
        fail(CoreErrorCode::Rejected, "Invalid Core rating time bounds");
}

PreferenceView CoreView::preference(std::string_view listener, std::string_view subject)
{
    auto preferences = annotations(listener, subject, "preference/1");
    PreferenceView preference{std::move(preferences), PersonalState::Unobserved, std::nullopt};
    if (preference.group.current) {
        for (const auto &head : preference.group.heads) {
            if (head.id != *preference.group.current) continue;
            preference.state = head.state;
            if (head.state == PersonalState::Set)
                preference.value = asText(*head.value) == "like" ? Preference::Like : Preference::Dislike;
            break;
        }
    }
    return preference;
}

ActiveRating CoreView::activeRating(std::string_view listener, std::string_view subject, const ActiveRatingPolicy &policy)
{
    auto ratings = annotations(listener, subject, "rating/1");
    return selectRating(ratings, policy);
}

PersonalView CoreView::personal(std::string_view listener, std::string_view subject, const ActiveRatingPolicy &policy)
{
    auto ratings = annotations(listener, subject, "rating/1");
    auto active = selectRating(ratings, policy);
    return {std::string(subject), std::move(ratings), std::move(active), preference(listener, subject)};
}

CitationBasis CoreView::citations(std::string_view revision)
{
    checkIdentity(revision);
    const auto id = identityRow(db, revision);
    Query root(db, "SELECT r.kind,a.edit_rid FROM record r LEFT JOIN annotation a ON a.rid=r.rid WHERE r.rid=?1", id);
    if (!root.next()) fail(CoreErrorCode::Unheld, "Core citation revision is unheld");
    if (!oneOf(root.text(0), "annotation|link")) return {BasisStatus::NoDeclaredBasis, {}, {}};
    const auto edit = root.integer(1);
    const auto citationsOf = [&](RowId row) {
        Query rows(db, R"(SELECT c.cited_rid,i.public_id FROM cites c JOIN identity i ON i.rid=c.cited_rid
            WHERE c.revision_rid=?1 ORDER BY i.public_id)", row);
        std::vector<std::pair<RowId, std::string>> result;
        while (rows.next()) {
            budget.step();
            budget.bytes(rows.text(1).size());
            result.emplace_back(rows.integer(0), rows.text(1));
        }
        return result;
    };
    const auto direct = citationsOf(*id);
    CitationBasis result{direct.empty() ? BasisStatus::NoDeclaredBasis : BasisStatus::Verifiable, {}, {}};
    if (direct.empty()) return result;
    const bool expand = coherent(edit);
    std::set<RowId> seen;
    const auto evaluate = [&](RowId row, const std::string &name) {
        if (!seen.insert(row).second) return;
        Query target(db, "SELECT r.kind,l.k FROM record r LEFT JOIN link l ON l.rid=r.rid WHERE r.rid=?1", row);
        if (!target.next() || !oneOf(target.text(0), "annotation|link|evidence")) {
            result.missing.push_back(name);
        } else if (target.text(0) == "link") {
            const auto keyId = target.integer(1);
            const auto state = [&] {
                if (trust.scope != AssertionTrust::Scope::Installation)
                    return summarize(heads(Link, keyId)).state;
                Query stateRow(db, "SELECT state FROM link_key WHERE k=?1", keyId);
                if (!stateRow.next()) fail(CoreErrorCode::Storage, "Missing Core link key");
                return static_cast<LinkState>(stateRow.integer(0));
            }();
            const auto key = publicLinkKey(db, keyId, budget);
            std::optional<AliasInertReason> inert;
            if (aliasRelation(key.relation)) {
                const auto relation = key.relation == "same-as" ? AliasRelation::SameAs : AliasRelation::SameListener;
                const auto &group = aliases(relation, key.from);
                const auto position = std::ranges::find(group.inert, key, &InertAlias::key);
                if (position != group.inert.end()) inert = position->reason;
                else if (state == LinkState::Conflicted) inert = AliasInertReason::Conflicted;
            }
            if (state != LinkState::Accepted || inert)
                result.ineffective.push_back({name, state, inert});
        }
    };
    for (const auto &[row, name] : direct) {
        if (expand && Query(db, "SELECT 1 FROM annotation WHERE rid=?1 AND edit_rid=?2", row, edit).next()) {
            for (const auto &[basis, basisName] : citationsOf(row)) evaluate(basis, basisName);
        } else {
            evaluate(row, name);
        }
    }
    if (!result.missing.empty()) result.status = BasisStatus::Unverifiable;
    std::ranges::sort(result.missing);
    std::ranges::sort(result.ineffective, {}, &IneffectiveCitation::id);
    return result;
}

}
