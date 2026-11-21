#include "domain/binding/RecordingBinding.h"

#include "domain/CoreViewsInternal.h"

#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <format>

namespace muzaiten::domain::binding {

std::string_view reasonName(Reason reason)
{
    switch (reason) {
    case Reason::MalformedKey: return "malformed-key";
    case Reason::CompetingDestinations: return "competing-destinations";
    case Reason::NoQualifiedDestination: return "no-qualified-destination";
    case Reason::MissingDuration: return "missing-duration";
    case Reason::IncompatibleDuration: return "incompatible-duration";
    case Reason::StandingNegative: return "standing-negative";
    case Reason::Unapproved: return "no-acceptance-act";
    case Reason::Disabled: return "rule-disabled";
    case Reason::Incomplete: return "incomplete-bucket";
    case Reason::UnverifiedObservation: return "unverified-observation";
    case Reason::AmbiguousKey: return "ambiguous-key";
    case Reason::ContradictedDuration: return "contradicted-duration";
    case Reason::UnverifiedDecision: return "unverified-decision";
    case Reason::ConflictingDecision: return "conflicting-decision";
    case Reason::ChangeLimit: return "change-limit";
    }
    return {};
}

}

namespace muzaiten::domain::detail {
namespace {

using namespace binding;
using namespace musicdata;
using Ids = std::set<std::string>;
using Reasons = std::set<Reason>;
constexpr auto recordingNamespace = "musicbrainz-recording";

LinkKey aliasKey(const std::string &left, const std::string &right)
{
    const auto [first, last] = std::minmax(left, right);
    return {first, "same-as", EntityTarget{last}};
}

std::optional<std::string> recordingKey(std::string_view raw)
{
    if (identifierNamespace(raw) != recordingNamespace) return {};
    return normalizeIdentifier(raw, true);
}

std::optional<std::uint64_t> positiveDuration(const Value *field)
{
    const auto *duration = get<std::uint64_t>(field);
    return duration && *duration != 0 ? std::optional(*duration) : std::nullopt;
}

CopyRead readFileEvidence(CopyWitness witness, const Value &body, std::string_view bucketKey, GraphBudget &budget)
{
    CopyRead result{std::move(witness), CopyState::Unverified, {}};
    const auto *value = member(body, "value");
    const auto *fields = member(value, "fields");
    const auto *capture = member(member(value, "extensions"), "org.muzaiten.file-tags");
    const auto *tags = member(capture, "tags");
    const auto *version = get<std::uint64_t>(member(capture, "version"));
    if (textMember(body, "subject") != result.witness.recording
        || text(member(member(value, "source"), "file")) != result.witness.file
        || !get<Value::Map>(fields) || !get<Value::Map>(tags)
        || !version || *version != 1 || text(member(capture, "capture")) != "taglib-property-map")
        return result;

    const auto *identifiers = member(fields, "identifiers");
    if (marked(identifiers)) return result;

    Ids keys;
    bool malformed = false;
    const auto remember = [&](std::string_view raw) {
        if (const auto normalized = recordingKey(raw))
            keys.insert(*normalized);
        else
            malformed = true;
    };
    for (const auto &identifier : items(identifiers)) {
        budget.step();
        if (identifierNamespace(asText(identifier)) == recordingNamespace)
            remember(asText(identifier));
    }

    for (const auto name : {"MUSICBRAINZ_TRACKID", "MUSICBRAINZ_RECORDINGID"}) {
        if (const auto *frame = member(tags, name)) {
            const auto *values = get<Value::Array>(frame);
            if (!values || values->empty()) malformed = true;
            for (const auto &raw : items(frame)) {
                budget.step();
                auto spelling = asText(raw);
                const auto first = spelling.find_first_not_of(" \t\r\n");
                if (first != spelling.npos)
                    spelling = spelling.substr(first, spelling.find_last_not_of(" \t\r\n") - first + 1);
                remember(std::format("{}:{}", recordingNamespace, spelling));
            }
        }
    }

    if (keys.size() > 1) result.state = CopyState::Ambiguous;
    else if (malformed) result.state = CopyState::Malformed;
    else if (keys.empty()) result.state = CopyState::NoKey;
    else if (*keys.begin() != bucketKey) result.state = CopyState::OtherKey;
    else result.state = CopyState::Member;
    result.duration = {positiveDuration(member(fields, "duration_ms")), result.witness.evidence, {}};
    return result;
}

class BindingRead {
public:
    BindingRead(const Database &database, GraphBudget &limit, const RecordingBucket &bucket)
        : db(database), budget(limit), input(bucket)
    {
        if (input.verifiedOwnership) independent.ignoredBindingRule = recordingMbidRule;
        else independent.ignoredLinkRule = recordingMbidRule;
    }

    std::optional<Value> evidence(std::string_view id, std::string_view kind)
    {
        budget.step();
        Query row(db, R"(SELECT r.body FROM identity i JOIN evidence e ON e.rid=i.rid
            JOIN record r ON r.rid=e.rid JOIN principal_trust t ON t.origin_rid=e.origin_rid
            WHERE i.public_id=?1 AND e.kind=?2)", id, kind);
        if (row.next()) return budget.decode(row.bytes(0));
        if (input.verifiedOwnership && kind == "private-metadata/1") {
            Query restored(db, R"(SELECT r.body FROM identity i JOIN ops_binding_restore b ON b.evidence=i.public_id
                JOIN evidence e ON e.rid=i.rid JOIN record r ON r.rid=e.rid
                WHERE i.public_id=?1 AND e.kind=?2 AND b.status='qualified' LIMIT 1)", id, kind);
            if (restored.next()) return budget.decode(restored.bytes(0));
        }
        return {};
    }

    bool held(std::string_view id)
    {
        budget.step();
        return Query(db, R"(SELECT 1 FROM identity i JOIN entity e ON e.rid=i.rid
            WHERE i.public_id=?1 AND e.kind=?2)", id, prefix(id)).next();
    }

    const std::vector<GraphHead> &independentHeads(RowId key)
    {
        if (auto found = heads.find(key); found != heads.end()) return found->second;
        return heads.emplace(key, keyHeads(db, {RecordKind::Link, key}, independent, budget)).first->second;
    }

    const std::vector<GraphHead> &exactHeads(const LinkKey &key)
    {
        budget.step();
        static const std::vector<GraphHead> empty;
        const auto row = exactLinkKey(db, key);
        return row ? independentHeads(*row) : empty;
    }

    const AliasGroup &component(const std::string &recording)
    {
        if (auto found = groups.find(recording); found != groups.end()) return *found->second;
        auto group = std::make_shared<AliasGroup>(
            readCanonical(db, AliasRelation::SameAs, recording, independent, budget));
        for (const auto &member : group->members)
            groups.emplace(member, group);
        return *group;
    }

    struct StoredDecision {
        Decision decision;
        RowId key;
        Value body;
    };

    std::optional<StoredDecision> acceptedDecision(const std::string &id)
    {
        auto act = revision(id);
        if (!act) return {};
        const auto &[key, body] = *act;
        if (textMember(body, "relation") != "same-as" || textMember(body, "state") != "accepted"
            || member(body, "sensitivity") || member(body, "private_derived")) return {};
        auto link = publicLinkKey(db, key, budget);
        if (prefix(link.from) != "recording") return {};
        return StoredDecision{{id, std::move(link)}, key, std::move(act->second)};
    }

    std::optional<std::pair<RowId, Value>> revision(std::string_view id)
    {
        budget.step();
        Query row(db, R"(SELECT l.k,r.body FROM identity i JOIN link l ON l.rid=i.rid
            JOIN record r ON r.rid=l.rid JOIN principal_trust t ON t.origin_rid=l.origin_rid
            WHERE i.public_id=?1)", id);
        if (row.next()) return std::pair(row.integer(0), budget.decode(row.bytes(1)));
        return {};
    }

    void addAuthority(std::string_view normalized, RecordingPreview &result, Reasons &reasons)
    {
        const auto recording = TypeId::forAuthorityRecord(normalized).format();
        const LinkKey key{recording, "identified-by", LiteralTarget{std::string(normalized)}};
        const auto &claims = exactHeads(key);
        collectObjections(key, claims, result.objections, reasons);
        if (!held(recording) || !verifiesAuthority(recording, normalized, claims)) return;

        Destination proof{recording, {}, {}, {}, {}, {}};
        Ids receipts;
        bool contradictory = false;
        for (const auto &claim : claims) {
            const auto record = revision(claim.id);
            if (!record) continue;
            bool verified = false;
            for (const auto &citation : items(member(record->second, "cites"))) {
                budget.step();
                const auto id = asText(citation);
                const auto basis = evidence(id, "authority-resolution/1");
                if (!basis || textMember(*basis, "subject") != recording) continue;
                const auto *value = member(*basis, "value");
                if (text(member(value, "requested")) != normalized) continue;
                const auto outcome = text(member(value, "outcome"));
                if (outcome == "same" && text(member(value, "resolved")) == normalized) {
                    receipts.emplace(id);
                    verified = true;
                } else if (outcome == "redirect" || outcome == "not-found") {
                    result.objections.push_back({claim.id, key});
                    result.objectionEvidence.emplace_back(id);
                    contradictory = true;
                }
            }
            if (verified) proof.authority.push_back({claim.id, key});
        }
        if (contradictory) reasons.insert(Reason::StandingNegative);
        if (contradictory || proof.authority.empty()) return;
        proof.authorityEvidence.assign(receipts.begin(), receipts.end());
        result.destinations.push_back(std::move(proof));
    }

    void addHuman(const HumanDecision &selection, const Ids &members,
        RecordingPreview &result, Reasons &reasons)
    {
        checkIdentity(selection.revision, "link");
        checkIdentity(selection.destination, "recording");
        const auto act = acceptedDecision(selection.revision);
        const bool ourAct = act && (input.verifiedOwnership
            ? Query(db, R"(SELECT 1 FROM identity i JOIN ops_binding_revision a ON a.revision=i.rid
                WHERE i.public_id=?1 AND a.rule=?2)", selection.revision, recordingMbidRule).next()
            : textMember(act->body, "rule") == recordingMbidRule);
        if (!act || ourAct) {
            reasons.insert(Reason::UnverifiedDecision);
            return;
        }
        const auto &first = act->decision.key.from;
        const auto &second = std::get<EntityTarget>(act->decision.key.to).id;
        const auto &other = selection.destination == first ? second : first;
        if ((selection.destination != first && selection.destination != second)
            || !held(selection.destination)) {
            reasons.insert(Reason::UnverifiedDecision);
            return;
        }
        if (!std::ranges::any_of(component(other).members, [&](const auto &id) { return members.contains(id); }))
            return;
        const auto &current = independentHeads(act->key);
        collectObjections(act->decision.key, current, result.objections, reasons);
        if (summarize(current).state != LinkState::Accepted
            || std::ranges::find(current, selection.revision, &GraphHead::id) == current.end()) return;
        auto found = std::ranges::find(result.destinations, selection.destination, &Destination::recording);
        if (found == result.destinations.end()) {
            result.destinations.push_back({selection.destination, {}, {}, {}, {}, {}});
            found = std::prev(result.destinations.end());
        }
        found->human.push_back(act->decision);
    }

    void readOwned(RecordingPreview &result, Reasons &reasons)
    {
        const Ids revisions(input.owned.begin(), input.owned.end());
        for (const auto &id : revisions) {
            checkIdentity(id, "link");
            const auto act = acceptedDecision(id);
            if (!act || textMember(act->body, "rule") != recordingMbidRule) {
                reasons.insert(Reason::UnverifiedDecision);
                continue;
            }
            const auto active = storedHeads(db, {RecordKind::Link, act->key}, budget);
            if (std::ranges::find(active, id, &GraphHead::id) != active.end())
                result.owned.push_back(act->decision);
        }
    }

    void withdrawals(const LinkKey &key, const std::vector<std::string> &ids, RecordingPreview &result)
    {
        const auto row = exactLinkKey(db, key);
        if (!row) fail(CoreErrorCode::Storage, "Owned recording link key is missing");
        std::vector<std::string> other;
        for (const auto &head : storedHeads(db, {RecordKind::Link, *row}, budget)) {
            if (head.state == "accepted" && !std::ranges::binary_search(ids, head.id))
                other.push_back(head.id);
        }
        if (!other.empty()) {
            // A retracted head beside a surviving acceptance would make this key conflicted.
            std::ranges::sort(other);
            result.deferredWithdrawals.push_back({key, ids, std::move(other)});
            return;
        }
        for (const auto &id : ids)
            result.retractions.push_back({id, key});
    }

    void includeComponent(const AliasGroup &group, Ids &relevant, RecordingPreview &result, Reasons &reasons)
    {
        for (const auto &member : group.members) {
            budget.step();
            relevant.insert(member);
        }
        for (const auto &inert : group.inert) {
            if (inert.reason != AliasInertReason::Negative) continue;
            collectObjections(inert.key, exactHeads(inert.key), result.objections, reasons);
        }
    }

    void readRelevantAliases(const Ids &relevant, RecordingPreview &result, Reasons &reasons)
    {
        std::set<RowId> visited;
        for (const auto &id : relevant) {
            const auto member = identityRow(db, id);
            if (!member) continue;
            for (const auto &sql : adjacency) {
                Query rows(db, sql, *member);
                while (rows.next()) {
                    budget.step();
                    const auto key = rows.integer(0);
                    if (!visited.insert(key).second) continue;
                    const auto other = publicId(db, rows.integer(1));
                    if (!relevant.contains(other)) continue;
                    const auto link = publicLinkKey(db, key, budget);
                    const auto &current = independentHeads(key);
                    collectObjections(link, current, result.objections, reasons);
                    if (summarize(current).state == LinkState::Accepted) {
                        for (const auto &head : current)
                            if (!head.privateDerived)
                                result.independent.push_back({head.id, link});
                    }
                }
            }
        }
    }

    static void collectObjections(const LinkKey &key, std::span<const GraphHead> current,
        std::vector<Decision> &objections, Reasons &reasons)
    {
        const bool conflict = summarize(current).state == LinkState::Conflicted;
        for (const auto &head : current) {
            if (conflict || head.state == "rejected" || head.state == "disputed") {
                reasons.insert(Reason::StandingNegative);
                objections.push_back({head.id, key});
            }
        }
    }

private:
    static constexpr const char *adjacency[]{
        "SELECT k,to_rid FROM link_key WHERE from_rid=?1 AND relation='same-as' AND to_rid IS NOT NULL",
        "SELECT k,from_rid FROM link_key WHERE to_rid=?1 AND relation='same-as' AND to_rid IS NOT NULL"
    };

    const Database &db;
    GraphBudget &budget;
    const RecordingBucket &input;
    GraphTrust independent;
    std::map<RowId, std::vector<GraphHead>> heads;
    std::map<std::string, std::shared_ptr<const AliasGroup>> groups;
};

Duration selectedDuration(const MetadataView &metadata)
{
    const auto field = std::ranges::find_if(metadata.fields,
        [](const MetadataField &candidate) { return candidate.name == "duration_ms"; });
    if (field == metadata.fields.end()) return {};
    return {positiveDuration(&field->value), field->id, field->conflicts};
}

void normalizeDestinations(std::vector<Destination> &destinations)
{
    // An eligible authority endpoint wins representation within the same
    // independently established component. Keep every particular support.
    std::ranges::sort(destinations, [](const Destination &a, const Destination &b) {
        if (a.component != b.component) return a.component < b.component;
        if (a.authority.empty() != b.authority.empty()) return !a.authority.empty();
        return a.recording < b.recording;
    });
}

struct Durations {
    void include(const Duration &duration, Reasons &reasons)
    {
        if (!duration.conflicts.empty()) reasons.insert(Reason::ContradictedDuration);
        if (!duration.milliseconds) {
            reasons.insert(Reason::MissingDuration);
            return;
        }
        shortest = std::min(shortest, *duration.milliseconds);
        longest = std::max(longest, *duration.milliseconds);
    }

    bool compatible() const
    {
        return longest == 0 || longest - shortest <= std::max<std::uint64_t>(3000, shortest / 50);
    }

    std::uint64_t shortest = UINT64_MAX, longest = 0;
};

template<class T>
void sortUnique(std::vector<T> &values)
{
    std::ranges::sort(values);
    auto tail = std::ranges::unique(values);
    values.erase(tail.begin(), tail.end());
}

void planActions(BindingRead &read, RecordingPreview &result, const RecordingBucket &bucket,
    const std::set<LinkKey> &wanted, Reasons &reasons)
{
    if (!bucket.complete || !bucket.enabled || !bucket.approved
        || reasons.contains(Reason::UnverifiedObservation) || reasons.contains(Reason::UnverifiedDecision)
        || recordingKey(bucket.key) != bucket.key) return;

    std::set<LinkKey> owned;
    std::map<LinkKey, std::vector<std::string>> withdrawing;
    for (const auto &act : result.owned) {
        owned.insert(act.key);
        if (!wanted.contains(act.key)) withdrawing[act.key].push_back(act.revision);
    }
    for (auto &[key, ids] : withdrawing) {
        std::ranges::sort(ids);
        read.withdrawals(key, ids, result);
    }
    std::ranges::sort(result.retractions);
    std::set<LinkKey> independent;
    for (const auto &act : result.independent) independent.insert(act.key);
    for (const auto &key : wanted)
        if (!owned.contains(key) && !independent.contains(key)) result.additions.push_back(key);

    result.changeCount = result.additions.size() + result.retractions.size();
    if (result.changeCount > bucket.changeLimit) {
        reasons.insert(Reason::ChangeLimit);
        result.additions.clear();
        result.retractions.clear();
    }
}

}

binding::RecordingPreview CoreView::recordingBinding(const binding::RecordingBucket &bucket, std::uint64_t frontier)
{
    if (bucket.copies.size() > maxBucketEntries || bucket.owned.size() > maxBucketEntries
        || bucket.human.size() > maxBucketEntries || bucket.key.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Recording binding bucket exceeds the input limit");

    BindingRead read(db, budget, bucket);
    RecordingPreview result{};
    result.frontier = frontier;
    Reasons reasons;
    const auto normalized = recordingKey(bucket.key);
    if (!normalized || *normalized != bucket.key) reasons.insert(Reason::MalformedKey);
    if (!bucket.complete) reasons.insert(Reason::Incomplete);
    if (!bucket.enabled) reasons.insert(Reason::Disabled);
    if (!bucket.approved) reasons.insert(Reason::Unapproved);

    Ids files, members, otherKeySubjects;
    Durations durations;
    for (const auto &witness : bucket.copies) {
        budget.step();
        checkIdentity(witness.file, "file");
        checkIdentity(witness.recording, "recording");
        checkIdentity(witness.evidence, "evidence");
        if (!files.insert(witness.file).second) fail(CoreErrorCode::Rejected, "Duplicate current file witness");
        const auto body = read.evidence(witness.evidence, "private-metadata/1");
        CopyRead copy{witness, CopyState::Unverified, {}};
        if (body && read.held(witness.file) && read.held(witness.recording))
            copy = readFileEvidence(witness, *body, normalized.value_or(""), budget);
        switch (copy.state) {
        case CopyState::Member:
            members.insert(witness.recording);
            durations.include(copy.duration, reasons);
            break;
        case CopyState::OtherKey: otherKeySubjects.insert(witness.recording); break;
        case CopyState::Malformed: reasons.insert(Reason::MalformedKey); break;
        case CopyState::Ambiguous: reasons.insert(Reason::AmbiguousKey); break;
        case CopyState::Unverified: reasons.insert(Reason::UnverifiedObservation); break;
        case CopyState::NoKey: break;
        }
        result.copies.push_back(std::move(copy));
    }
    if (std::ranges::any_of(members, [&](const auto &id) { return otherKeySubjects.contains(id); }))
        reasons.insert(Reason::AmbiguousKey);
    result.members.assign(members.begin(), members.end());
    std::ranges::sort(result.copies, {}, &CopyRead::witness);

    if (normalized && *normalized == bucket.key)
        read.addAuthority(*normalized, result, reasons);
    std::vector<HumanDecision> human(bucket.human.begin(), bucket.human.end());
    sortUnique(human);
    for (const auto &decision : human) read.addHuman(decision, members, result, reasons);
    read.readOwned(result, reasons);

    Ids relevant;
    std::set<const AliasGroup *> seenGroups;
    for (const auto &recording : members) {
        const auto &group = read.component(recording);
        if (seenGroups.insert(&group).second) read.includeComponent(group, relevant, result, reasons);
        if (normalized) {
            const LinkKey key{recording, "identified-by", LiteralTarget{*normalized}};
            read.collectObjections(key, read.exactHeads(key), result.objections, reasons);
        }
    }
    for (auto &destination : result.destinations) {
        const auto &group = read.component(destination.recording);
        if (seenGroups.insert(&group).second) read.includeComponent(group, relevant, result, reasons);
        for (const auto &member : group.members) budget.bytes(member.size());
        destination.component = group.members;
        destination.duration = selectedDuration(
            metadata({destination.recording, {destination.recording}, {}}, true));
        durations.include(destination.duration, reasons);
        sortUnique(destination.authority);
    }
    read.readRelevantAliases(relevant, result, reasons);
    sortUnique(result.independent);
    normalizeDestinations(result.destinations);

    std::set<std::vector<std::string>> components;
    for (const auto &destination : result.destinations) components.insert(destination.component);
    if (components.empty()) reasons.insert(Reason::NoQualifiedDestination);
    if (components.size() > 1) reasons.insert(Reason::CompetingDestinations);
    if (!durations.compatible()) reasons.insert(Reason::IncompatibleDuration);

    std::set<LinkKey> wanted;
    if (reasons.empty() && !members.empty()) {
        const auto &destination = result.destinations.front();
        const auto inDestination = [&](const std::string &id) {
            return std::ranges::binary_search(destination.component, id);
        };
        Ids supported;
        for (const auto &act : result.owned) {
            const auto &from = act.key.from;
            const auto &to = std::get<EntityTarget>(act.key.to).id;
            if (members.contains(from) && inDestination(to)) supported.insert(from);
            else if (members.contains(to) && inDestination(from)) supported.insert(to);
            else continue;
            wanted.insert(act.key);
        }
        for (const auto &member : members) {
            if (inDestination(member) || supported.contains(member)) continue;
            const auto key = aliasKey(member, destination.recording);
            const auto &current = read.exactHeads(key);
            if (!current.empty() && (summarize(current).state != LinkState::Accepted
                || std::ranges::any_of(current, &GraphHead::privateDerived))) {
                reasons.insert(Reason::ConflictingDecision);
                for (const auto &head : current) result.objections.push_back({head.id, key});
            }
            wanted.insert(key);
        }
        if (!reasons.empty()) wanted.clear();
    }
    sortUnique(result.objections);
    sortUnique(result.objectionEvidence);
    planActions(read, result, bucket, wanted, reasons);
    result.reasons.assign(reasons.begin(), reasons.end());
    return result;
}

}
