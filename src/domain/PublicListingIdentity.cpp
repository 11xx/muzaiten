#include "domain/PublicListingIdentity.h"

#include "domain/CoreSchema.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <algorithm>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;

bool hasAccountObservationBinding(const Database &db, std::string_view listingId, RowId schemaVer)
{
    if (schemaVer >= observationCoordinateSchemaVersion) {
        if (Query(db, R"(SELECT 1 FROM ops_observation_identity
            WHERE scope=1 AND public_id=?1 AND record_kind='listing' LIMIT 1)", listingId).next())
            return true;
        if (Query(db, R"(SELECT 1 FROM ops_observation_identity_v29
            WHERE public_id=?1 AND record_kind='listing' LIMIT 1)", listingId).next())
            return true;
    } else if (schemaVer >= observationSchemaVersion) {
        if (Query(db, R"(SELECT 1 FROM ops_observation_identity
            WHERE public_id=?1 AND record_kind='listing' LIMIT 1)", listingId).next())
            return true;
    }
    return false;
}

bool heldPublicListingBody(const Database &db, std::string_view listingId,
    std::string_view expectedService, std::string_view expectedKey, GraphBudget &budget,
    RowId *ridOut = nullptr, std::string *serviceOut = nullptr, std::string *keyOut = nullptr)
{
    if (listingId.empty() || prefix(listingId) != "listing") return false;
    Query rec(db, R"(SELECT i.rid,r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
        WHERE i.public_id=?1 AND e.kind='listing')", listingId);
    if (!rec.next()) return false;
    const RowId rid = rec.integer(0);
    const auto body = budget.decode(rec.bytes(1));
    if (textMember(body, "scope") != "public") return false;
    if (!textMember(body, "instance").empty()) return false;
    const auto service = textMember(body, "service");
    const auto key = textMember(body, "key");
    if (service.empty() || key.empty() || !isRegisteredService(service)) return false;
    if (!expectedService.empty() && service != expectedService) return false;
    if (!expectedKey.empty() && key != expectedKey) return false;
    const auto schemaVer = pragma(db, "PRAGMA user_version");
    if (hasAccountObservationBinding(db, listingId, schemaVer)) return false;
    if (ridOut) *ridOut = rid;
    if (serviceOut) serviceOut->assign(service);
    if (keyOut) keyOut->assign(key);
    return true;
}

struct ListingTargets {
    bool conflicted = false;
    std::set<std::string> canonicalRecordings;
    std::set<std::string> directRecordings;
    std::set<std::string> listingOfLinks;
};

ListingTargets collectAcceptedListingTargets(const Database &db, RowId listingRid, GraphBudget &budget)
{
    ListingTargets out;
    const GraphTrust trust{};
    Query links(db, R"(SELECT k.k,k.state,k.negative,k.to_rid,i.public_id
        FROM link_key k LEFT JOIN identity i ON i.rid=k.to_rid
        WHERE k.from_rid=?1 AND k.relation='listing-of' AND k.to_rid IS NOT NULL
        ORDER BY k.k)", listingRid);
    while (links.next()) {
        budget.step();
        const RowId keyRow = links.integer(0);
        const auto state = static_cast<LinkState>(links.integer(1));
        const bool negative = links.integer(2) != 0;
        if (state == LinkState::Conflicted) {
            out.conflicted = true;
            return out;
        }
        if (state != LinkState::Accepted) continue;
        if (negative) {
            out.conflicted = true;
            return out;
        }
        const auto heads = storedHeads(db, {RecordKind::Link, keyRow}, budget);
        if (heads.empty()) continue;
        std::vector<std::string> acceptedPublicHeads;
        for (const auto &head : heads) {
            if (head.state != "accepted") {
                out.conflicted = true;
                return out;
            }
            if (!head.privateDerived)
                acceptedPublicHeads.push_back(head.id);
        }
        if (acceptedPublicHeads.empty()) continue;

        const RowId targetRid = links.integer(3);
        const std::string targetId(links.text(4));
        const auto targetKind = prefix(targetId);
        if (targetKind == "recording") {
            if (!Query(db, "SELECT 1 FROM entity WHERE rid=?1 AND kind='recording'", targetRid).next()) {
                out.conflicted = true;
                return out;
            }
            const auto group = readCanonical(db, AliasRelation::SameAs, targetId, trust, budget);
            out.canonicalRecordings.insert(group.canonical);
            out.directRecordings.insert(targetId);
            out.listingOfLinks.insert(acceptedPublicHeads.begin(), acceptedPublicHeads.end());
        } else if (targetKind == "track") {
            Query plays(db, R"(SELECT k.k,k.state,k.negative,k.to_rid,r.public_id
                FROM link_key k JOIN identity r ON r.rid=k.to_rid
                WHERE k.from_rid=?1 AND k.relation='plays-recording' AND k.to_rid IS NOT NULL)", targetRid);
            bool foundRecording = false;
            while (plays.next()) {
                budget.step();
                const auto playState = static_cast<LinkState>(plays.integer(1));
                if (playState == LinkState::Conflicted) {
                    out.conflicted = true;
                    return out;
                }
                if (playState != LinkState::Accepted || plays.integer(2) != 0) continue;
                if (!Query(db, "SELECT 1 FROM entity WHERE rid=?1 AND kind='recording'", plays.integer(3)).next()) {
                    out.conflicted = true;
                    return out;
                }
                const auto group = readCanonical(db, AliasRelation::SameAs, plays.text(4), trust, budget);
                out.canonicalRecordings.insert(group.canonical);
                foundRecording = true;
            }
            if (!foundRecording) {
                out.conflicted = true;
                return out;
            }
        } else {
            out.conflicted = true;
            return out;
        }
    }
    return out;
}

bool directSameAsBlocked(const Database &db, std::string_view a, std::string_view b,
    bool rejectCandidate, GraphBudget &budget)
{
    if (a == b) return false;
    const auto first = std::min(a, b);
    const auto second = std::max(a, b);
    const auto keyRow = exactLinkKey(db, {std::string(first), "same-as", EntityTarget{std::string(second)}});
    if (!keyRow) return false;
    const auto heads = storedHeads(db, {RecordKind::Link, *keyRow}, budget);
    if (heads.empty()) return false;
    const auto summary = summarize(heads);
    if (summary.negative || summary.state == LinkState::Conflicted) return true;
    for (const auto &head : heads) {
        if (head.state == "rejected" || head.state == "disputed" || head.state == "retracted")
            return true;
        if (rejectCandidate && head.state == "candidate")
            return true;
    }
    return false;
}

} // namespace

PublicPairLookup inspectHeldPublicListing(const Database &db, std::string_view listingId,
    std::string_view expectedService, std::string_view expectedKey, GraphBudget &budget)
{
    RowId listingRid = 0;
    if (!heldPublicListingBody(db, listingId, expectedService, expectedKey, budget, &listingRid))
        return {PublicPairLookupStatus::None, std::nullopt};

    const auto targets = collectAcceptedListingTargets(db, listingRid, budget);
    if (targets.conflicted || targets.canonicalRecordings.size() > 1)
        return {PublicPairLookupStatus::Ambiguous, std::nullopt};
    if (targets.canonicalRecordings.empty() || targets.directRecordings.empty() || targets.listingOfLinks.empty())
        return {PublicPairLookupStatus::None, std::nullopt};

    const std::string canonicalRecording = *targets.canonicalRecordings.begin();
    const std::string actualRecording = targets.directRecordings.contains(canonicalRecording)
        ? canonicalRecording
        : *targets.directRecordings.begin();
    const auto listingGroup = readCanonical(db, AliasRelation::SameAs, listingId, GraphTrust{}, budget);

    return {
        PublicPairLookupStatus::Unique,
        PublicListingPair{
            std::string(listingId),
            listingGroup.canonical,
            actualRecording,
            canonicalRecording,
            {targets.listingOfLinks.begin(), targets.listingOfLinks.end()},
        },
    };
}

PublicPairLookup findUniquePublicListingPair(const Database &db, std::string_view service,
    std::string_view key, GraphBudget &budget, const std::set<std::string> &excludeListings)
{
    if (service.empty() || key.empty() || !isRegisteredService(service))
        return {PublicPairLookupStatus::None, std::nullopt};
    if (pragma(db, "PRAGMA user_version") < observationCoordinateSchemaVersion)
        return {PublicPairLookupStatus::None, std::nullopt};

    Query candidates(db, R"(SELECT i.public_id FROM ops_portable_listing_key s
        JOIN identity i ON i.rid=s.rid
        WHERE s.service=?1 AND s.instance='' AND s.opaque_key=?2
        ORDER BY i.public_id)", service, key);

    std::vector<PublicListingPair> proven;
    while (candidates.next()) {
        budget.step();
        const std::string candidateId(candidates.text(0));
        if (excludeListings.contains(candidateId)) continue;
        const auto inspected = inspectHeldPublicListing(db, candidateId, service, key, budget);
        if (inspected.status == PublicPairLookupStatus::Ambiguous)
            return {PublicPairLookupStatus::Ambiguous, std::nullopt};
        if (inspected.status == PublicPairLookupStatus::Unique && inspected.pair)
            proven.push_back(*inspected.pair);
    }

    if (proven.empty())
        return {PublicPairLookupStatus::None, std::nullopt};

    const std::string &canonicalListing = proven.front().canonicalListing;
    const std::string &canonicalRecording = proven.front().canonicalRecording;
    for (std::size_t i = 1; i < proven.size(); ++i) {
        if (proven[i].canonicalListing != canonicalListing
            || proven[i].canonicalRecording != canonicalRecording) {
            return {PublicPairLookupStatus::Ambiguous, std::nullopt};
        }
    }

    // Verify that no other member of the canonical listing alias group maps
    // via accepted listing-of to a conflicting recording.
    const auto listingGroup = readCanonical(db, AliasRelation::SameAs, canonicalListing, GraphTrust{}, budget);
    for (const auto &member : listingGroup.members) {
        budget.step();
        if (excludeListings.contains(member)) continue;
        const auto memberRid = identityRow(db, member);
        if (!memberRid) continue;
        const auto memberTargets = collectAcceptedListingTargets(db, *memberRid, budget);
        if (memberTargets.conflicted)
            return {PublicPairLookupStatus::Ambiguous, std::nullopt};
        for (const auto &targetCanon : memberTargets.canonicalRecordings) {
            if (targetCanon != canonicalRecording)
                return {PublicPairLookupStatus::Ambiguous, std::nullopt};
        }
    }

    std::set<std::string> allLinks;
    const PublicListingPair *selected = &proven.front();
    for (const auto &item : proven) {
        allLinks.insert(item.listingOfLinks.begin(), item.listingOfLinks.end());
        if (item.listingId == canonicalListing)
            selected = &item;
    }

    PublicListingPair merged = *selected;
    merged.listingOfLinks.assign(allLinks.begin(), allLinks.end());
    return {PublicPairLookupStatus::Unique, std::move(merged)};
}

bool sameAsPairBlockedByStandingState(const Database &db, std::string_view idA,
    std::string_view idB, GraphBudget &budget, bool rejectCandidate)
{
    if (idA.empty() || idB.empty() || idA == idB) return false;
    if (directSameAsBlocked(db, idA, idB, rejectCandidate, budget))
        return true;

    const GraphTrust trust{};
    const auto groupA = readCanonical(db, AliasRelation::SameAs, idA, trust, budget);
    const auto groupB = readCanonical(db, AliasRelation::SameAs, idB, trust, budget);
    if (groupA.canonical == groupB.canonical) return false;

    for (const auto &memberA : groupA.members) {
        for (const auto &memberB : groupB.members) {
            budget.step();
            if (directSameAsBlocked(db, memberA, memberB, /*rejectCandidate=*/false, budget))
                return true;
        }
    }
    return false;
}

}
