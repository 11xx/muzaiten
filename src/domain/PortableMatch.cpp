#include "domain/PortableMatch.h"

#include "domain/CoreGraph.h"
#include "domain/CoreSchema.h"
#include "domain/PairProtocol.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QDateTime>
#include <algorithm>
#include <map>
#include <set>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
using Identifiers = std::set<std::string>;
using Proofs = std::map<std::string, Identifiers>;
constexpr std::string_view matchRule = "org.muzaiten.portable-match/1";

bool qualified(const Database &db, std::string_view subject, std::string_view term,
    const GraphHead &head, GraphBudget &budget)
{
    if (head.privateDerived) return false;
    Query cites(db, R"(SELECT r.body FROM cites c JOIN record r ON r.rid=c.cited_rid
        WHERE c.revision_rid=?1 AND r.kind='evidence')", head.row);
    while (cites.next()) {
        budget.step();
        auto evidence = budget.decode(cites.bytes(0));
        if (textMember(evidence, "subject") != subject) continue;
        const auto kind = textMember(evidence, "kind");
        const auto *value = member(evidence, "value");
        if (kind == "authority-resolution/1" && textMember(*value, "requested") == term
            && textMember(*value, "outcome") == "same" && textMember(*value, "resolved") == term)
            return true;
    }
    return false;
}

void proofs(const Database &db, Proofs &found, std::string_view id, RowId key, std::string_view term, GraphBudget &budget)
{
    const auto heads = keyHeads(db, {RecordKind::Link, key}, GraphTrust{AssertionTrust{AssertionTrust::Scope::All, {}}}, budget);
    if (summarize(heads).state != LinkState::Accepted) return;
    for (const auto &head : heads) {
        budget.step();
        if (head.state == "accepted" && qualified(db, id, term, head, budget))
            found[std::string(id)].insert(head.id);
    }
}

struct Offer {
    PortableMatch display;
    Identifiers evidence;
};

std::vector<Offer> offers(const Database &db, std::string_view recording)
{
    checkIdentity(recording, "recording");
    const auto row = identityRow(db, recording);
    if (!row || !Query(db, "SELECT 1 FROM entity WHERE rid=?1 AND kind='recording'", *row).next())
        fail(CoreErrorCode::Unheld, "Recording is unavailable");
    GraphBudget budget({}, 65536);
    std::vector<Offer> result;
    const auto offer = [&](const std::string &other, std::string basis, Identifiers evidence, std::string label = {}) {
        if (other == recording) return;
        if (result.size() >= 128) fail(CoreErrorCode::ResourceRefused, "Too many recording matches");
        result.push_back({{std::string(recording), other, std::move(basis), false, std::move(label)}, std::move(evidence)});
    };
    const auto direction = [&](std::string_view other) {
        return LinkKey{std::string(std::min(recording, other)), "same-as",
            EntityTarget{std::string(std::max(recording, other))}};
    };
    const auto independent = [&](std::string_view other) {
        const auto match = readLinkHeads(db, direction(other), {});
        if (match.negative || match.state == LinkState::Accepted || match.state == LinkState::Conflicted) return false;
        const auto group = readCanonical(db, AliasRelation::SameAs, recording, GraphTrust{}, budget);
        return !std::ranges::binary_search(group.members, other);
    };
    Query keys(db, R"(SELECT x.normalized FROM link_key k JOIN identifier_link x ON x.k=k.k
        WHERE k.from_rid=?1 AND k.relation='identified-by' GROUP BY x.normalized ORDER BY x.normalized)", *row);
    while (keys.next()) {
        budget.step();
        const auto term = keys.text(0);
        if (identifierSubjectKind(term) != "recording") continue;
        Query matching(db, R"(SELECT i.public_id,k.k,k.to_term FROM identifier_link x
            JOIN link_key k USING(k) JOIN identity i ON i.rid=k.from_rid JOIN entity e ON e.rid=i.rid
            WHERE x.normalized=?1 AND e.kind='recording')", term);
        Proofs byRecording;
        while (matching.next()) {
            budget.step();
            proofs(db, byRecording, matching.text(0), matching.integer(1), matching.text(2), budget);
        }
        const auto current = byRecording.find(std::string(recording));
        if (byRecording.size() != 2 || current == byRecording.end()) continue;
        const auto other = current == byRecording.begin() ? std::next(current) : byRecording.begin();
        if (!independent(other->first)) continue;
        auto evidence = current->second;
        evidence.insert(other->second.begin(), other->second.end());
        offer(other->first, std::string(term), std::move(evidence));
    }

    // Start from either endpoint. At least one accepted edge for the
    // exact coordinate must start at a listing issued by this installation.
    const bool hasObservationScope = pragma(db, "PRAGMA user_version") >= observationCoordinateSchemaVersion;
    Query sourceKeys(db, R"(SELECT DISTINCT s.service,s.instance,s.opaque_key
        FROM link_key k INDEXED BY link_to CROSS JOIN ops_portable_listing_key s ON s.rid=k.from_rid
        WHERE k.to_rid=?1 AND k.relation='listing-of' AND k.state=3 AND s.instance<>'' ORDER BY 1,2,3)", *row);
    while (sourceKeys.next()) {
        budget.step();
        const auto service = sourceKeys.text(0);
        const auto instance = sourceKeys.text(1);
        const auto key = sourceKeys.text(2);
        const char *matchedSql = hasObservationScope
            ? R"(SELECT l.k,t.public_id,o.account FROM ops_portable_listing_key s
                CROSS JOIN link_key l ON l.from_rid=s.rid AND l.relation='listing-of' AND l.state=3
                CROSS JOIN entity e ON e.rid=l.to_rid AND e.kind='recording'
                CROSS JOIN identity t ON t.rid=e.rid CROSS JOIN identity q ON q.rid=s.rid
                LEFT JOIN ops_observation_identity o ON o.scope=1 AND o.public_id=q.public_id AND o.record_kind='listing'
                    AND o.service=s.service AND o.opaque_key=s.opaque_key
                    AND o.extension || '/' || o.account || '/' || o.item || '/recording'=s.instance
                WHERE s.service=?1 AND s.instance=?2 AND s.opaque_key=?3 AND s.instance<>'')"
            : R"(SELECT l.k,t.public_id,o.account FROM ops_portable_listing_key s
                CROSS JOIN link_key l ON l.from_rid=s.rid AND l.relation='listing-of' AND l.state=3
                CROSS JOIN entity e ON e.rid=l.to_rid AND e.kind='recording'
                CROSS JOIN identity t ON t.rid=e.rid CROSS JOIN identity q ON q.rid=s.rid
                LEFT JOIN ops_observation_identity o ON o.public_id=q.public_id AND o.record_kind='listing'
                    AND o.service=s.service AND o.opaque_key=s.opaque_key
                    AND o.extension || '/' || o.account || '/' || o.item || '/recording'=s.instance
                WHERE s.service=?1 AND s.instance=?2 AND s.opaque_key=?3 AND s.instance<>'')";
        Query matched(db, matchedSql, service, instance, key);
        Proofs candidates;
        bool local = false;
        while (matched.next()) {
            budget.step();
            for (const auto &head : storedHeads(db, {RecordKind::Link, matched.integer(0)}, budget)) {
                if (head.state != "accepted" || head.privateDerived) continue;
                candidates[std::string(matched.text(1))].insert(head.id);
                local |= !matched.null(2);
            }
        }
        if (!local || candidates.size() != 2 || !candidates.contains(std::string(recording))) continue;
        const auto first = candidates.begin(), last = std::next(first);
        const auto &other = first->first == recording ? *last : *first;
        if (!independent(other.first)) continue;
        Identifiers evidence = first->second;
        evidence.insert(last->second.begin(), last->second.end());

        Sha256 identity;
        for (const auto coordinate : {service, instance, key}) {
            identity.addIndex(coordinate.size());
            identity.addText(coordinate);
        }
        for (const auto &link : evidence) identity.addText(link);
        constexpr char digits[] = "0123456789abcdef";
        std::string basis = "account:";
        for (const auto byte : identity.finish()) {
            basis.push_back(digits[byte >> 4]);
            basis.push_back(digits[byte & 15]);
        }
        std::string label = std::string(service) + " / " + std::string(instance) + " / " + std::string(key);
        offer(other.first, std::move(basis), std::move(evidence), std::move(label));
    }

    const auto installation = readInstallation(db);
    Query revs(db, R"(SELECT k.k,a.public_id,k.to_term,r.body FROM link_key k JOIN identity a ON a.rid=k.from_rid
        JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid JOIN record r ON r.rid=h.rid
        JOIN identity origin ON origin.rid=l.origin_rid
        WHERE (k.from_rid=?1 OR k.to_rid=?1) AND k.relation='same-as' AND k.state=3
            AND l.state='accepted' AND origin.public_id=?2)", *row, installation.writerOrigin);
    while (revs.next()) {
        budget.step();
        auto body = budget.decode(revs.bytes(3));
        if (textMember(body, "rule") != matchRule) continue;
        const auto heads = storedHeads(db, {RecordKind::Link, revs.integer(0)}, budget);
        if (std::ranges::count_if(heads, [](const auto &head) { return head.state == "accepted"; }) != 1) continue;
        const auto other = revs.text(1) == recording ? revs.text(2) : revs.text(1);
        if (result.size() >= 128) fail(CoreErrorCode::ResourceRefused, "Too many recording matches");
        result.push_back({{std::string(recording), std::string(other), std::string(textMember(body, "id")), true, {}}, {}});
    }
    return result;
}

Value values(const Identifiers &ids)
{
    Value::Array array;
    for (const auto &id : ids) array.push_back(stringValue(id));
    return {std::move(array)};
}

}

CoreResult<std::vector<PortableMatch>> portableMatches(const CorePath &path, std::string_view recording)
{
    return storeResult([&] {
        const auto store = checkedResult(CoreStore::open(path));
        const auto &db = PairProtocol::sql(store);
        auto choices = offers(db, recording);
        std::vector<PortableMatch> result;
        for (auto &item : choices) result.push_back(std::move(item.display));
        return result;
    });
}

CoreResult<CoreCommand> portableMatchCommand(const CorePath &path, const PortableMatch &match)
{
    return storeResult([&] {
        const auto store = checkedResult(CoreStore::open(path));
        const auto &db = PairProtocol::sql(store);
        const auto choices = offers(db, match.recording);
        const auto choice = std::ranges::find_if(choices, [&](const auto &entry) {
            return entry.display.other == match.other && entry.display.withdraw == match.withdraw
                && entry.display.basis == match.basis;
        });
        if (choice == choices.end()) fail(CoreErrorCode::StaleRevision, "Recording match evidence changed");
        const auto installation = readInstallation(db);
        const auto id = TypeId::mint("link").format();
        const auto first = std::min(match.recording, match.other), second = std::max(match.recording, match.other);
        auto body = object();
        setMember(body, "id", stringValue(id));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "at", Value{static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch())});
        setMember(body, "from", stringValue(first));
        setMember(body, "to", stringValue(second));
        setMember(body, "relation", stringValue("same-as"));
        setMember(body, "state", stringValue(match.withdraw ? "retracted" : "accepted"));
        setMember(body, "rule", stringValue(matchRule));
        if (match.withdraw) {
            setMember(body, "supersedes", values({match.basis}));
        } else {
            Identifiers parents;
            const auto key = exactLinkKey(db, {first, "same-as", EntityTarget{second}});
            if (key) {
                GraphBudget budget;
                for (const auto &head : storedHeads(db, {RecordKind::Link, *key}, budget)) {
                    Query held(db, R"(SELECT r.body FROM record r JOIN link l USING(rid)
                        JOIN identity o ON o.rid=l.origin_rid WHERE l.rid=?1 AND o.public_id=?2)",
                        head.row, installation.writerOrigin);
                    if (held.next() && textMember(decodeRecord(held.bytes(0)), "rule") == matchRule)
                        parents.insert(head.id);
                }
            }
            setMember(body, "supersedes", values(parents));
            setMember(body, "cites", values(choice->evidence));
        }
        AdmitCatalogue batch;
        batch.origin = installation.writerOrigin;
        batch.records.push_back({RecordKind::Link, encodeRecord(body)});
        return CoreCommand{id, std::move(batch), installation.frontier};
    });
}

}
