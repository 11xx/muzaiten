#include "domain/CoreViewsInternal.h"

#include "musicdata/ReaderRules.h"

#include <algorithm>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using Scope = AssertionTrust::Scope;

}

CoreView::CoreView(const Database &database, const CoreViewOptions &options)
    : budget(options.cancelled, options.maxRows, options.maxBytes), db(database), trust([&] {
        checkTrust(options.trust);
        return GraphTrust(options.trust);
    }())
{
    budget.step();
}

void checkCoreViewSubject(std::string_view subject)
{
    checkIdentity(subject);
    if (!coreCatalogueOwnerKind(musicdata::prefix(subject)))
        fail(CoreErrorCode::WrongOwner, "Subject is outside Core catalogue scope");
}

bool CoreView::admits(std::string_view origin, bool installed) const
{
    return trust.scope == Scope::All || (trust.scope == Scope::Installation && installed)
        || (trust.scope == Scope::Selected && trust.origins.contains(origin));
}

std::vector<GraphHead> CoreView::heads(RecordKind kind, RowId key)
{
    return trust.scope == Scope::Installation ? storedHeads(db, {kind, key}, budget)
                                              : keyHeads(db, {kind, key}, trust, budget);
}

const AliasGroup &CoreView::aliases(AliasRelation relation, std::string_view member)
{
    budget.step();
    const auto key = std::pair(relation, std::string(member));
    if (const auto found = aliasCache.find(key); found != aliasCache.end())
        return *found->second;

    auto group = std::make_shared<AliasGroup>(readCanonical(db, relation, member, trust, budget));
    for (const auto &id : group->members)
        aliasCache.emplace(std::pair(relation, id), group);
    return *aliasCache.at(key);
}

std::vector<ViewLinkKey> CoreView::links(RowId member, std::string_view relation, LinkDirection direction)
{
    if (trust.scope == Scope::Selected && trust.origins.empty()) return {};
    const auto sql = direction == LinkDirection::From
        ? R"(SELECT k,from_rid,to_rid,to_term,state FROM link_key WHERE from_rid=?1 AND relation=?2)"
        : R"(SELECT k,from_rid,to_rid,to_term,state FROM link_key
            WHERE to_rid=?1 AND relation=?2 AND to_rid IS NOT NULL)";
    Query rows(db, sql, member, relation);
    std::vector<ViewLinkKey> result;
    while (rows.next()) {
        budget.step();
        const auto key = rows.integer(0);
        auto state = static_cast<LinkState>(rows.integer(4));
        if (trust.scope != Scope::Installation)
            state = summarize(heads(RecordKind::Link, key)).state;
        if (state == LinkState::Inactive) continue;
        budget.bytes(rows.text(3).size());
        result.push_back({key, rows.integer(1), rows.null(2) ? std::nullopt : std::optional(rows.integer(2)),
            std::string(rows.text(3)), state});
    }
    return result;
}

std::vector<std::string> CoreView::linkIds(RowId key)
{
    std::vector<std::string> ids;
    for (auto &head : heads(RecordKind::Link, key))
        ids.push_back(std::move(head.id));
    std::ranges::sort(ids);
    return ids;
}

musicdata::Value GraphBudget::decode(ByteView body)
{
    step();
    bytes(body.size());
    try {
        std::size_t retained = 0;
        auto value = decodeRecord(body, std::min<std::size_t>(byteAllowance(), 16 * 1024 * 1024), &retained);
        bytes(retained);
        return value;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "RESOURCE-REFUSED") throw;
        fail(CoreErrorCode::ResourceRefused, "Core view exceeds the decoded value limit");
    }
}

std::optional<musicdata::Value> CoreView::entity(std::string_view member)
{
    const auto type = prefix(member);
    const auto sql = type == "track"
        ? "SELECT t.body FROM identity i JOIN track t ON t.track_rid=i.rid WHERE i.public_id=?1 AND ?2='track'"
        : "SELECT r.body FROM identity i JOIN record r ON r.rid=i.rid WHERE i.public_id=?1 AND r.kind=?2";
    Query row(db, sql, member, type);
    return row.next() ? std::optional(decode(row.bytes(0))) : std::nullopt;
}

void CoreView::observations(std::string_view subject, std::span<const std::string_view> kinds,
    const std::function<void(musicdata::Value)> &visit)
{
    if (trust.scope == Scope::Selected && trust.origins.empty()) return;
    for (const auto kind : kinds) {
        budget.step();
        Query rows(db, R"(SELECT r.body,o.public_id,
            EXISTS(SELECT 1 FROM principal_trust t WHERE t.origin_rid=e.origin_rid)
            FROM identity i CROSS JOIN evidence e JOIN record r ON r.rid=e.rid
            LEFT JOIN identity o ON o.rid=e.origin_rid WHERE i.public_id=?1 AND e.subject_rid=i.rid AND e.kind=?2)",
            subject, kind);
        while (rows.next()) {
            budget.step();
            if (admits(rows.text(1), rows.integer(2) != 0))
                visit(decode(rows.bytes(0)));
        }
    }
}

std::vector<std::string> CoreView::covers(std::string_view subject)
{
    checkIdentity(subject, "artwork");
    const auto member = identityRow(db, subject);
    std::set<std::string> result;
    if (member) {
        for (const auto direction : {LinkDirection::From, LinkDirection::To}) {
            for (const auto &key : links(*member, "similar-cover", direction)) {
                if (key.state != LinkState::Accepted || !key.to) continue;
                bool hasPdq2Rule = false;
                for (const auto &head : heads(RecordKind::Link, key.key)) {
                    if (head.state != "accepted") continue;
                    Query bodyRow(db, "SELECT body FROM record WHERE rid=?1", head.row);
                    if (!bodyRow.next()) continue;
                    const auto linkBody = decode(bodyRow.bytes(0));
                    if (textMember(linkBody, "rule") == "pdq-close/2") {
                        hasPdq2Rule = true;
                        break;
                    }
                }
                if (!hasPdq2Rule) continue;
                const auto other = direction == LinkDirection::From ? *key.to : key.from;
                Query row(db, "SELECT i.public_id FROM entity e JOIN identity i ON i.rid=e.rid WHERE e.rid=?1 AND e.kind='artwork'", other);
                if (row.next()) {
                    budget.bytes(row.text(0).size());
                    result.emplace(row.text(0));
                }
            }
        }
    }
    return {result.begin(), result.end()};
}

std::vector<std::string> CoreView::depictedArtworks(std::string_view subject)
{
    const auto &group = aliases(AliasRelation::SameAs, subject);
    std::vector<std::string> members;
    members.reserve(group.members.size() + 1);
    members.emplace_back(subject);
    if (!group.canonical.empty() && group.canonical != subject)
        members.push_back(group.canonical);
    for (const auto &m : group.members) {
        if (m != subject && m != group.canonical)
            members.push_back(m);
    }

    std::vector<std::string> ordered;
    std::set<std::string> seen;
    for (const auto &memberId : members) {
        const auto memberRid = identityRow(db, memberId);
        if (!memberRid) continue;
        for (const auto &link : links(*memberRid, "depicted-by", LinkDirection::From)) {
            if (link.state != LinkState::Accepted || !link.to) continue;
            Query artRow(db, "SELECT i.public_id FROM entity e JOIN identity i ON i.rid=e.rid WHERE e.rid=?1 AND e.kind='artwork'", *link.to);
            if (!artRow.next()) continue;
            const std::string primaryArtId(artRow.text(0));
            const auto &artGroup = aliases(AliasRelation::SameAs, primaryArtId);
            if (seen.insert(primaryArtId).second) {
                budget.bytes(primaryArtId.size());
                ordered.push_back(primaryArtId);
            }
            for (const auto &am : artGroup.members) {
                if (seen.insert(am).second) {
                    budget.bytes(am.size());
                    ordered.push_back(am);
                }
            }
        }
    }
    return ordered;
}

}
