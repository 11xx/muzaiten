#include "domain/CoreViewsInternal.h"

#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <algorithm>
#include <limits>
#include <tuple>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using Ids = std::set<std::string>;
using Identifiers = std::map<std::string, Ids>;

constexpr std::string_view metadataKinds[]{"catalogue-metadata/1", "private-metadata/1"};
constexpr std::string_view resolutionKind[]{"authority-resolution/1"};

std::string normalizedIdentifier(std::string_view key)
{
    if (key.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Core identifier exceeds the byte limit");
    auto result = normalizeIdentifier(key, true);
    if (!result) fail(CoreErrorCode::Rejected, "Invalid Core identifier");
    return std::move(*result);
}

std::vector<IdentifierKey> identifierEntries(const Identifiers &keys)
{
    std::vector<IdentifierKey> result;
    for (const auto &[key, ids] : keys)
        result.push_back({std::string(identifierNamespace(key)), key, {ids.begin(), ids.end()}});
    std::ranges::sort(result, [](const auto &a, const auto &b) {
        return std::tie(a.nameSpace, a.key) < std::tie(b.nameSpace, b.key);
    });
    return result;
}

std::optional<std::string> optionalText(const Value &body, std::string_view key)
{
    const auto *value = get<std::string>(member(body, key));
    return value ? std::optional(*value) : std::nullopt;
}

MetadataSource observationSource(const Value &body)
{
    const auto &value = *member(body, "value");
    if (textMember(body, "kind") == "catalogue-metadata/1") {
        return CatalogueMetadataSource{std::string(textMember(value, "service")),
            std::string(textMember(value, "item")), std::string(textMember(value, "key"))};
    }
    const auto &source = *member(value, "source");
    if (const auto id = optionalText(source, "file")) return FileMetadataSource{*id};
    if (const auto id = optionalText(source, "listing")) return ListingMetadataSource{*id};
    return PrivateMetadataSource{std::string(textMember(source, "key"))};
}

struct FieldObservation {
    std::string id;
    ViewTime at;
    Bytes value;
};

struct RankedField {
    const FieldObservation *winner = nullptr;
    std::size_t rank = std::numeric_limits<std::size_t>::max();
    bool conflict = false;
    std::vector<std::string> observations;

    void consider(std::size_t nextRank, const FieldObservation &candidate)
    {
        if (nextRank > rank) return;
        if (nextRank < rank) {
            rank = nextRank;
            observations.clear();
            winner = nullptr;
            conflict = false;
        }
        observations.push_back(candidate.id);
        conflict |= winner && winner->value != candidate.value;
        if (!winner || std::tie(candidate.at, candidate.id) > std::tie(winner->at, winner->id))
            winner = &candidate;
    }
};

Value cloneValue(const Value &value)
{
    return std::visit([](const auto &item) -> Value {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, Value::Array>) {
            Value::Array copy;
            copy.reserve(item.size());
            for (const auto &element : item) copy.push_back(cloneValue(element));
            return Value{std::move(copy)};
        } else if constexpr (std::is_same_v<T, Value::Map>) {
            Value::Map copy;
            copy.reserve(item.size());
            for (const auto &[k, v] : item) copy.emplace_back(cloneValue(k), cloneValue(v));
            return Value{std::move(copy)};
        } else if constexpr (std::is_same_v<T, Tag>) {
            return Value{Tag{item.number, item.item ? std::make_unique<Value>(cloneValue(*item.item)) : nullptr}};
        } else {
            return Value{item};
        }
    }, value.data);
}

}

CoreView::TrackBindings CoreView::playTracks(const AliasGroup &recording)
{
    TrackBindings tracks;
    for (const auto &member : recording.members) {
        budget.step();
        const auto row = identityRow(db, member);
        if (!row) continue;
        for (const auto &key : links(*row, "plays-recording", LinkDirection::To)) {
            if (key.state != LinkState::Accepted) continue;
            Query track(db, R"(SELECT i.public_id FROM track t JOIN identity i ON i.rid=t.track_rid
                WHERE t.track_rid=?1)", key.from);
            if (!track.next()) continue;
            budget.bytes(track.text(0).size());
            auto &ids = tracks[std::string(track.text(0))];
            ids.append_range(linkIds(key.key));
        }
    }
    return tracks;
}

std::vector<RecordingSource> CoreView::sources(const AliasGroup &group, const TrackBindings &tracks,
    bool includeUnacceptedFiles)
{
    TrackBindings targets;
    for (const auto &member : group.members)
        targets.try_emplace(member);
    for (const auto &[track, acts] : tracks) {
        const auto &trackGroup = aliases(AliasRelation::SameAs, track);
        for (const auto &member : trackGroup.members) {
            budget.step();
            auto &ids = targets[member];
            for (const auto &id : acts) {
                budget.step();
                budget.bytes(id.size());
                ids.push_back(id);
            }
        }
    }

    std::map<std::string, RecordingSource> found;
    for (auto &[target, acts] : targets) {
        budget.step();
        const auto rid = identityRow(db, target);
        if (!rid) continue;
        std::ranges::sort(acts);
        std::optional<std::string> release;
        if (prefix(target) == "track") {
            Query owner(db, R"(SELECT i.public_id FROM track t JOIN identity i ON i.rid=t.release_rid
                WHERE t.track_rid=?1)", *rid);
            if (owner.next()) release.emplace(owner.text(0));
        }
        for (const auto relation : {"file-of", "listing-of"}) {
            const auto type = relation == std::string_view("file-of") ? "file" : "listing";
            if (includeUnacceptedFiles && type == std::string_view("listing")) continue;
            for (const auto &key : links(*rid, relation, LinkDirection::To)) {
                if (key.state != LinkState::Accepted && !includeUnacceptedFiles) continue;
                const auto id = publicId(db, key.from);
                const auto body = entity(id);
                if (!body || prefix(id) != type) continue;
                const bool file = prefix(id) == "file";
                const bool accountListing = !file && textMember(*body, "scope") == "account";
                std::string sourceId = id;
                if (!file && !accountListing && textMember(*body, "scope") == "public") {
                    const auto &listingGroup = aliases(AliasRelation::SameAs, id);
                    if (listingGroup.members.size() > 1) {
                        const auto canonBody = entity(listingGroup.canonical);
                        if (canonBody && prefix(listingGroup.canonical) == "listing"
                            && textMember(*canonBody, "scope") == "public") {
                            sourceId = listingGroup.canonical;
                        } else {
                            for (const auto &memberId : listingGroup.members) {
                                budget.step();
                                if (prefix(memberId) != "listing") continue;
                                const auto memberBody = entity(memberId);
                                if (memberBody && textMember(*memberBody, "scope") == "public") {
                                    sourceId = memberId;
                                    break;
                                }
                            }
                        }
                    }
                }
                auto source = found.find(sourceId);
                if (source == found.end()) {
                    budget.bytes(sourceId.size());
                    source = found.emplace(sourceId, RecordingSource{sourceId,
                        file ? RecordingSourceKind::File : RecordingSourceKind::Listing,
                        file || accountListing, {}}).first;
                }
                if (key.state != LinkState::Accepted) continue;
                budget.bytes(target.size() + (release ? release->size() : 0));
                for (const auto &play : acts) {
                    budget.step();
                    budget.bytes(play.size());
                }
                auto bindingLinks = linkIds(key.key);
                auto existing = std::ranges::find_if(source->second.bindings, [&](const SourceBinding &b) {
                    return b.target == target && b.playsRecording == acts && b.release == release;
                });
                if (existing != source->second.bindings.end()) {
                    existing->links.insert(existing->links.end(), bindingLinks.begin(), bindingLinks.end());
                    std::ranges::sort(existing->links);
                    existing->links.erase(std::unique(existing->links.begin(), existing->links.end()),
                                          existing->links.end());
                } else {
                    source->second.bindings.push_back({target, std::move(bindingLinks), acts, release});
                }
            }
        }
    }
    std::vector<RecordingSource> result;
    for (auto &[id, source] : found) result.push_back(std::move(source));
    return result;
}

SubjectIdentifiers CoreView::identifiers(const AliasGroup &group, const TrackBindings &tracks)
{
    Identifiers accepted, candidates, stated;
    for (const auto &subject : group.members) {
        budget.step();
        const auto row = identityRow(db, subject);
        if (!row) continue;
        for (const auto &key : links(*row, "identified-by", LinkDirection::From)) {
            if (key.state == LinkState::Accepted || key.state == LinkState::Candidate) {
                auto &into = key.state == LinkState::Accepted ? accepted : candidates;
                into[key.term].insert_range(linkIds(key.key));
            }
        }
    }
    const auto observe = [&](std::string_view subject) {
        observations(subject, metadataKinds, [&](const Value &body) {
            const auto *fields = member(member(body, "value"), "fields");
            const auto id = textMember(body, "id");
            for (const auto &field : items(member(fields, "identifiers"))) {
                budget.step();
                const auto raw = asText(field);
                budget.bytes(raw.size() + id.size());
                stated[std::string(raw)].emplace(id);
            }
        });
    };
    for (const auto &member : group.members) observe(member);
    for (const auto &[track, ids] : tracks) observe(track);
    return {group.canonical, identifierEntries(accepted), identifierEntries(candidates), identifierEntries(stated)};
}

IdentifierLookup CoreView::lookupIdentifier(std::string_view normalized, bool observationsAndCandidates)
{
    IdentifierLookup result{std::string(normalized), IdentifierLookupState::Unmatched, {}, {}, {}, {}};
    if (trust.scope == AssertionTrust::Scope::Selected && trust.origins.empty()) return result;

    struct Match {
        Ids subjects, links;
        bool verified = false;
    };
    std::map<std::string, Match> matches;
    Query rows(db, R"(SELECT k.k,s.public_id,k.state,k.verifies,k.to_term FROM identifier_link x
        JOIN link_key k ON k.k=x.k JOIN identity s ON s.rid=k.from_rid WHERE x.normalized=?1)", normalized);
    std::vector<std::pair<std::string, IdentifierCandidate>> candidates;
    while (rows.next()) {
        budget.step();
        const auto key = rows.integer(0);
        const auto subject = rows.text(1);
        auto state = static_cast<LinkState>(rows.integer(2));
        bool verified = rows.integer(3) != 0;
        if (trust.scope != AssertionTrust::Scope::Installation) {
            const auto current = heads(RecordKind::Link, key);
            state = summarize(current).state;
            verified = state == LinkState::Accepted && verifiesAuthority(subject, rows.text(4), current);
        }
        if (state == LinkState::Accepted) {
            const auto &group = aliases(AliasRelation::SameAs, subject);
            budget.bytes(group.canonical.size() + subject.size());
            auto &match = matches[group.canonical];
            match.subjects.emplace(subject);
            match.links.insert_range(linkIds(key));
            match.verified |= verified && subject == group.canonical;
        } else if (observationsAndCandidates && state != LinkState::Inactive) {
            budget.bytes(subject.size() + rows.text(4).size());
            candidates.push_back({std::string(rows.text(4)), {std::string(subject), state, linkIds(key)}});
        }
    }
    for (const auto &[canonical, match] : matches)
        result.matches.push_back({canonical, {match.subjects.begin(), match.subjects.end()},
            {match.links.begin(), match.links.end()}, match.verified});
    result.state = matches.empty() ? IdentifierLookupState::Unmatched
        : matches.size() == 1 ? IdentifierLookupState::Unique : IdentifierLookupState::Ambiguous;
    if (!observationsAndCandidates) return result;
    std::ranges::sort(candidates, [](const auto &a, const auto &b) {
        return std::tie(a.second.subject, a.first) < std::tie(b.second.subject, b.first);
    });
    for (auto &[raw, candidate] : candidates) result.candidates.push_back(std::move(candidate));

    Query evidence(db, R"(SELECT x.kind,i.public_id,o.public_id,
        EXISTS(SELECT 1 FROM principal_trust t WHERE t.origin_rid=e.origin_rid)
        FROM identifier_observation x JOIN evidence e ON e.rid=x.rid JOIN identity i ON i.rid=x.rid
        LEFT JOIN identity o ON o.rid=e.origin_rid WHERE x.literal=?1)", normalized);
    while (evidence.next()) {
        budget.step();
        if (!admits(evidence.text(2), evidence.integer(3) != 0)) continue;
        budget.bytes(evidence.text(1).size());
        auto &ids = evidence.integer(0) ? result.resolutions : result.stated;
        ids.emplace_back(evidence.text(1));
    }
    std::ranges::sort(result.resolutions);
    std::ranges::sort(result.stated);
    return result;
}

IdentifierLookup CoreView::identifier(std::string_view key)
{
    return lookupIdentifier(normalizedIdentifier(key), true);
}

PreferredIdentifier CoreView::preferred(std::string_view subject, std::span<const std::string> namespaces,
    std::span<const std::string> keys)
{
    checkCoreViewSubject(subject);
    if (namespaces.size() > maxCoreViewPage || keys.size() > maxCoreViewPage)
        fail(CoreErrorCode::ResourceRefused, "Core preferred identifier policy exceeds the entry limit");
    std::map<std::string, std::size_t> ranks;
    for (const auto &name : namespaces) {
        budget.step();
        budget.bytes(name.size());
        if (name.empty() || name.contains(':')) fail(CoreErrorCode::Rejected, "Invalid identifier namespace");
        ranks.try_emplace(normalizeIdentifierNamespace(name), ranks.size());
    }
    std::vector<std::string> preferred;
    for (const auto &key : keys) {
        budget.bytes(key.size());
        preferred.push_back(normalizedIdentifier(key));
    }

    const auto &group = aliases(AliasRelation::SameAs, subject);
    auto best = ranks.size();
    Identifiers candidates;
    for (const auto &member : group.members) {
        budget.step();
        const auto row = identityRow(db, member);
        if (!row || ranks.empty()) continue;
        for (const auto &key : links(*row, "identified-by", LinkDirection::From)) {
            if (key.state != LinkState::Accepted) continue;
            const auto rank = ranks.find(std::string(identifierNamespace(key.term)));
            if (rank == ranks.end() || rank->second > best) continue;
            if (rank->second < best) {
                best = rank->second;
                candidates.clear();
            }
            candidates[key.term].insert_range(linkIds(key.key));
        }
    }
    PreferredIdentifier result{group.canonical, PreferredIdentifierState::Assigned, std::nullopt,
        group.canonical, {}, {}, {}, false};
    const auto explicitlyPreferred = std::ranges::find_if(preferred, [&](const auto &key) {
        return candidates.contains(key);
    });
    if (explicitlyPreferred != preferred.end()) result.identifier = *explicitlyPreferred;
    else if (candidates.size() == 1) result.identifier = candidates.begin()->first;
    if (result.identifier) {
        const auto lookup = lookupIdentifier(*result.identifier, false);
        if (lookup.state == IdentifierLookupState::Unique && lookup.matches.front().canonical == group.canonical) {
            result.handle = *result.identifier;
            result.verified = lookup.matches.front().verified;
        } else {
            result.identifier.reset();
        }
    }
    if (result.identifier) result.state = PreferredIdentifierState::Preferred;
    else if (!candidates.empty()) result.state = PreferredIdentifierState::Ambiguous;
    Ids links, resolutions;
    for (const auto &[key, ids] : candidates) {
        result.candidates.push_back(key);
        links.insert_range(ids);
    }
    for (const auto &member : group.members) {
        observations(member, resolutionKind, [&](const Value &body) {
            resolutions.emplace(textMember(body, "id"));
        });
    }
    result.resolutions.assign(resolutions.begin(), resolutions.end());
    result.links.assign(links.begin(), links.end());
    return result;
}

void CoreView::prioritizeMetadata(std::span<const MetadataSource> priorities)
{
    if (priorities.size() > maxCoreViewPage)
        fail(CoreErrorCode::ResourceRefused, "Core metadata policy exceeds the source limit");
    for (const auto &source : priorities) {
        budget.step();
        const auto charge = [&](std::size_t count) {
            if (count > CatalogueBatch::maxRecordBytes)
                fail(CoreErrorCode::ResourceRefused, "Core metadata source policy exceeds the entry byte limit");
            budget.bytes(count);
        };
        std::visit([&](const auto &value) {
            using Source = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Source, CatalogueMetadataSource>) {
                charge(value.service.size());
                charge(value.item.size());
                charge(value.key.size());
                if (value.key.empty() || value.key.contains("://") || !isCatalogueSource(value.service, value.item))
                    fail(CoreErrorCode::Rejected, "Invalid catalogue metadata source");
            } else if constexpr (std::is_same_v<Source, PrivateMetadataSource>) {
                charge(value.key.size());
                if (value.key.empty()) fail(CoreErrorCode::Rejected, "Empty private metadata key");
            } else {
                charge(value.id.size());
                checkIdentity(value.id, std::is_same_v<Source, FileMetadataSource> ? "file" : "listing");
            }
        }, source);
        metadataRanks.try_emplace(source, metadataRanks.size());
    }
}

MetadataView CoreView::metadata(const AliasGroup &group, bool catalogueOnly,
    const musicdata::Value *preloadedCanonical)
{
    // Intern the lineage once, even when its key is large and the observation
    // contributes many fields.
    std::map<MetadataSource, std::size_t> lineages;
    std::vector<std::size_t> lineageRanks;
    std::map<std::pair<std::string, std::size_t>, FieldObservation> current;

    MetadataView result{group.canonical, {}, {}};
    for (const auto &memberId : group.members) {
        const auto kinds = std::span(metadataKinds);
        observations(memberId, catalogueOnly ? kinds.first(1) : kinds, [&](Value body) {
            const auto id = textMember(body, "id");
            const auto at = ViewTime::read(member(body, "at"));
            auto source = observationSource(body);
            const auto [lineage, inserted] = lineages.try_emplace(source, lineages.size());
            if (inserted) {
                const auto priority = metadataRanks.find(source);
                lineageRanks.push_back(priority == metadataRanks.end() ? metadataRanks.size() : priority->second);
            }
            auto &fields = std::get<Value::Map>(editMember(*editMember(body, "value"), "fields")->data);
            std::vector<ObservedMetadataField> observed;
            for (auto &[field, value] : fields) {
                budget.step();
                const auto name = asText(field);
                if (name != "identifiers" && !marked(&value)) {
                    const auto key = std::pair(std::string(name), lineage->second);
                    const auto previous = current.find(key);
                    if (previous == current.end() || std::tie(at, id) > std::tie(previous->second.at, previous->second.id)) {
                        auto encoded = encodeRecord(value);
                        budget.bytes(encoded.size());
                        current.insert_or_assign(key, FieldObservation{std::string(id), at, std::move(encoded)});
                    }
                }
                observed.push_back({std::string(name), std::move(value)});
            }
            std::ranges::sort(observed, {}, &ObservedMetadataField::name);
            result.observations.push_back({std::string(id), memberId, optionalText(body, "origin"),
                optionalText(*member(body, "value"), "supplier"), at, std::move(source), std::move(observed)});
        });
    }
    std::ranges::sort(result.observations, {}, &MetadataObservation::id);

    std::map<std::string, RankedField> selected;
    for (const auto &[key, candidate] : current) {
        budget.step();
        const auto &[field, lineage] = key;
        selected[field].consider(lineageRanks[lineage], candidate);
    }
    for (auto &[field, selection] : selected) {
        budget.step();
        auto &conflicts = selection.observations;
        if (selection.conflict) std::ranges::sort(conflicts);
        else conflicts.clear();
        result.fields.push_back({field, decode(selection.winner->value), MetadataBasis::Observation,
            selection.winner->id, std::move(conflicts)});
    }

    auto heldId = std::string_view(group.canonical);
    if (preloadedCanonical) {
        for (const auto &[field, value] : std::get<Value::Map>(preloadedCanonical->data)) {
            budget.step();
            const auto name = asText(field);
            if (name != "identifiers" && isMetadataField(prefix(heldId), name) && !selected.contains(std::string(name))
                && !std::holds_alternative<std::monostate>(value.data) && !marked(&value)) {
                result.fields.push_back({std::string(name), cloneValue(value), MetadataBasis::Entity,
                    std::string(heldId), {}});
            }
        }
    } else {
        auto held = entity(heldId);
        if (!held) {
            for (const auto &member : group.members) {
                budget.step();
                if (member == heldId) continue;
                if ((held = entity(member))) {
                    heldId = member;
                    break;
                }
            }
        }
        if (held) {
            for (auto &[field, value] : std::get<Value::Map>(held->data)) {
                budget.step();
                const auto name = asText(field);
                if (name != "identifiers" && isMetadataField(prefix(heldId), name) && !selected.contains(std::string(name))
                    && !std::holds_alternative<std::monostate>(value.data) && !marked(&value)) {
                    result.fields.push_back({std::string(name), std::move(value), MetadataBasis::Entity,
                        std::string(heldId), {}});
                }
            }
        }
    }
    std::ranges::sort(result.fields, {}, &MetadataField::name);
    return result;
}

SubjectIdentifiers CoreView::subjectIdentifiers(std::string_view subject)
{
    checkCoreViewSubject(subject);
    const auto &group = aliases(AliasRelation::SameAs, subject);
    return identifiers(group, prefix(subject) == "recording" ? playTracks(group) : TrackBindings{});
}

MetadataView CoreView::metadataView(std::string_view subject)
{
    checkCoreViewSubject(subject);
    if (!oneOf(prefix(subject), "artist|work|release_group|release|recording|track"))
        fail(CoreErrorCode::WrongOwner, "Subject does not have a Core metadata view");
    return metadata(aliases(AliasRelation::SameAs, subject));
}

MetadataView CoreView::exactCatalogueMetadata(std::string_view subject,
    const musicdata::Value *preloadedEntity)
{
    return metadata({std::string(subject), {std::string(subject)}, {}}, true, preloadedEntity);
}

PublicCatalogueDisplay CoreView::publicListingCatalogueDisplay(std::string_view listingId,
    std::string_view fallbackRecordingId)
{
    PublicCatalogueDisplay result;
    std::set<std::string> recordings;
    std::set<std::string> tracks;

    const auto collectFromListing = [&](RowId listingRid) {
        for (const auto &key : links(listingRid, "listing-of", LinkDirection::From)) {
            if (key.state != LinkState::Accepted || !key.to) continue;
            const auto target = publicId(db, *key.to);
            const auto kind = prefix(target);
            if (kind == "recording") {
                recordings.insert(aliases(AliasRelation::SameAs, target).canonical);
            } else if (kind == "track") {
                tracks.insert(aliases(AliasRelation::SameAs, target).canonical);
                for (const auto &play : links(*key.to, "plays-recording", LinkDirection::From)) {
                    if (play.state != LinkState::Accepted || !play.to) continue;
                    const auto rec = publicId(db, *play.to);
                    if (prefix(rec) == "recording")
                        recordings.insert(aliases(AliasRelation::SameAs, rec).canonical);
                }
            }
        }
    };

    if (!listingId.empty()) {
        if (prefix(listingId) != "listing") return result;
        const auto listingBody = entity(listingId);
        if (!listingBody || textMember(*listingBody, "scope") != "public") return result;
        const auto &listingGroup = aliases(AliasRelation::SameAs, listingId);
        for (const auto &memberId : listingGroup.members) {
            budget.step();
            if (prefix(memberId) != "listing") continue;
            if (memberId != listingId) {
                const auto memberBody = entity(memberId);
                if (!memberBody || textMember(*memberBody, "scope") != "public") continue;
            }
            const auto memberRid = identityRow(db, memberId);
            if (!memberRid) continue;
            collectFromListing(*memberRid);
        }
        if (recordings.size() > 1) return result;
        if (recordings.empty() && !fallbackRecordingId.empty() && prefix(fallbackRecordingId) == "recording"
            && identityRow(db, fallbackRecordingId)) {
            recordings.insert(aliases(AliasRelation::SameAs, fallbackRecordingId).canonical);
        }
    } else if (!fallbackRecordingId.empty() && prefix(fallbackRecordingId) == "recording"
               && identityRow(db, fallbackRecordingId)) {
        const auto &group = aliases(AliasRelation::SameAs, fallbackRecordingId);
        const auto srcs = sources(group, playTracks(group));
        const bool hasPublicListing = std::ranges::any_of(srcs, [](const RecordingSource &src) {
            return src.kind == RecordingSourceKind::Listing && !src.privateSource;
        });
        if (!hasPublicListing) return result;
        recordings.insert(group.canonical);
    } else {
        return result;
    }

    const auto extractFrom = [&](std::string_view subject) {
        const auto meta = metadata(aliases(AliasRelation::SameAs, subject), /*catalogueOnly=*/true);
        if (!meta.observations.empty()) result.hasCatalogueMetadata = true;
        for (const auto &field : meta.fields) {
            if (field.basis != MetadataBasis::Observation) continue;
            if (field.name == "title" && result.title.empty()) {
                if (const auto *val = get<std::string>(&field.value); val && !val->empty())
                    result.title = *val;
            } else if (field.name == "duration_ms" && result.durationMs == 0) {
                if (const auto *val = get<std::uint64_t>(&field.value); val && *val > 0)
                    result.durationMs = *val;
            }
        }
    };

    if (recordings.size() == 1)
        extractFrom(*recordings.begin());
    if ((result.title.empty() || result.durationMs == 0) && tracks.size() == 1)
        extractFrom(*tracks.begin());
    return result;
}

const AliasGroup &CoreView::sourceGroup(std::string_view recording)
{
    checkIdentity(recording, "recording");
    return aliases(AliasRelation::SameAs, recording);
}

std::vector<RecordingSource> CoreView::recordingSources(std::string_view recording)
{
    const auto &group = sourceGroup(recording);
    return sources(group, playTracks(group));
}

std::vector<RecordingSource> CoreView::ratingFiles(std::string_view recording)
{
    const auto &group = sourceGroup(recording);
    return sources(group, playTracks(group), true);
}

CatalogueView CoreView::catalogue(std::string_view subject)
{
    checkCoreViewSubject(subject);
    const auto &group = aliases(AliasRelation::SameAs, subject);
    const bool recording = prefix(subject) == "recording";
    const auto tracks = recording ? playTracks(group) : TrackBindings{};
    return {std::string(subject), identifiers(group, tracks), metadata(group),
        recording ? sources(group, tracks) : std::vector<RecordingSource>{}};
}

}
