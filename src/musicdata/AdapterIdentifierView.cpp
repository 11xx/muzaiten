#include "AdapterViewInternal.h"

#include <ranges>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
constexpr auto identifierRule = "IDENTIFIER-QUERY";
using Key = const AssertionKey *;
using KeyIds = std::pmr::map<std::string_view, ViewIdSet>;

std::string requireNormalized(const Value *value)
{
    auto normalized = normalizeIdentifier(requireText(value, identifierRule), true);
    requireRule(normalized.has_value(), identifierRule);
    return std::move(*normalized);
}

std::string_view stateName(LinkState state)
{
    switch (state) {
    case LinkState::Candidate: return "candidate";
    case LinkState::Conflicted: return "conflicted";
    case LinkState::Rejected: return "rejected";
    default: throw CodecError("ADAPTER-STATE");
    }
}

void outputKeys(ViewOutput &out, const KeyIds &keys)
{
    // Separate scheme grouping from key ordering, since a prefix can be a different scheme.
    const auto memory = keys.get_allocator().resource();
    using Item = const KeyIds::value_type *;
    std::pmr::multimap<std::string_view, Item> schemes(memory);
    for (const auto &key : keys)
        schemes.emplace(identifierNamespace(key.first), &key);
    out.literal("{");
    std::string_view groupSeparator;
    for (auto it = schemes.begin(); it != schemes.end();) {
        const auto scheme = it->first;
        out.literal(groupSeparator);
        out.text(scheme);
        out.literal(":{");
        groupSeparator = ",";
        std::string_view separator;
        do {
            const auto &[key, ids] = *it++->second;
            out.literal(separator);
            out.text(key);
            out.literal(":");
            out.ids(ids);
            separator = ",";
        } while (it != schemes.end() && it->first == scheme);
        out.literal("}");
    }
    out.literal("}");
}

struct IdentifierMatch {
    explicit IdentifierMatch(std::pmr::memory_resource *memory) : subjects(memory), links(memory) {}
    ViewIdSet subjects, links;
};

struct IdentifierLookup {
    explicit IdentifierLookup(std::pmr::memory_resource *memory) : matches(memory), candidates(memory) {}
    std::pmr::map<std::string_view, IdentifierMatch> matches;
    std::pmr::vector<Key> candidates;
};

class Identifiers {
public:
    Identifiers(AdapterViewGraph &view, ViewHoldings &store, const ViewTrust &policy, TransformContext &owner)
        : graph(view), holdings(store), trust(policy), context(owner), memory(&owner.memory),
          aliases(view.aliases("same-as")) {}

    void outputSubject(std::string_view subject, ViewOutput &out)
    {
        KeyIds accepted(memory), candidates(memory), stated(memory);
        const auto canonical = aliases.canon(subject);
        const auto members = viewMembers(aliases, subject);
        const auto [first, last] = graph.links("identified-by");
        for (const auto &[relation, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            if (aliases.canon(key->fields[0]) != canonical)
                continue;
            const auto state = graph.link(*key).state;
            if (state == LinkState::Accepted || state == LinkState::Candidate)
                addHeads((state == LinkState::Accepted ? accepted : candidates)[key->fields[2]], *key);
        }

        ViewIdSet observed(members.begin(), members.end(), memory);
        if (prefix(subject) == "recording") {
            const auto [begin, end] = graph.links("plays-recording");
            for (const auto &[relation, key] : std::ranges::subrange(begin, end)) {
                context.checkpoint();
                if (aliases.canon(key->fields[2]) == canonical && graph.linkEffective(*key))
                    observed.emplace(key->fields[0]);
            }
        }
        subjectEvidence(observed, [&](const Value &body) {
            if (!isMetadataObservation(body))
                return;
            const auto codes = member(member(member(body, "value"), "fields"), "identifiers");
            for (const auto &code : items(codes)) {
                context.checkpoint();
                stated[graph.retain(asText(code))].emplace(graph.retain(textMember(body, "id")));
            }
        });
        out.literal("{\"canonical\":");
        out.text(canonical);
        out.literal(",\"accepted\":");
        outputKeys(out, accepted);
        out.literal(",\"candidates\":");
        outputKeys(out, candidates);
        out.literal(",\"stated\":");
        outputKeys(out, stated);
        out.literal("}");
    }

    void outputLookup(std::string_view normalized, ViewOutput &out)
    {
        const auto lookup = findMatches(normalized, true);
        ViewIdSet resolutions(memory), stated(memory);
        holdings.scan(Evidence, [&](const Value &body) {
            if (!trust.admits(textMember(body, "origin")))
                return;
            const auto *value = member(body, "value");
            if (textMember(body, "kind") == "authority-resolution/1") {
                if (text(member(value, "requested")) == normalized || text(member(value, "resolved")) == normalized)
                    resolutions.emplace(graph.retain(textMember(body, "id")));
            } else if (isMetadataObservation(body)) {
                const auto &keys = items(member(member(value, "fields"), "identifiers"));
                if (std::ranges::binary_search(keys, normalized, {}, asText))
                    stated.emplace(graph.retain(textMember(body, "id")));
            }
        });
        out.literal("{\"identifier\":");
        out.text(normalized);
        out.literal(",\"state\":");
        out.text(lookup.matches.empty() ? "unmatched" : lookup.matches.size() == 1 ? "unique" : "ambiguous");
        out.literal(",\"matches\":");
        out.array(lookup.matches, [&](const auto &row) {
            out.literal("{\"canonical\":");
            out.text(row.first);
            out.literal(",\"subjects\":");
            out.ids(row.second.subjects);
            out.literal(",\"links\":");
            out.ids(row.second.links);
            out.literal("}");
        });
        out.literal(",\"candidates\":");
        out.array(lookup.candidates, [&](const auto *key) {
            ViewIdSet ids(memory);
            addHeads(ids, *key);
            out.literal("{\"subject\":");
            out.text(key->fields[0]);
            out.literal(",\"state\":");
            out.text(stateName(graph.link(*key).state));
            out.literal(",\"links\":");
            out.ids(ids);
            out.literal("}");
        });
        out.literal(",\"resolutions\":");
        out.ids(resolutions);
        out.literal(",\"stated\":");
        out.ids(stated);
        out.literal("}");
    }

    void outputPreferred(std::string_view subject, const Value &request, ViewOutput &out)
    {
        const auto *namespaces = get<Value::Array>(member(request, "namespaces"));
        requireRule(namespaces, identifierRule);
        std::pmr::map<std::pmr::string, std::size_t, std::less<>> ranks(memory);
        for (const auto &name : *namespaces) {
            const auto space = requireText(&name, identifierRule);
            requireRule(!space.empty() && !space.contains(':'), identifierRule);
            ranks.try_emplace(std::pmr::string(normalizeIdentifierNamespace(space), memory), ranks.size());
        }
        const auto *preference = member(request, "prefer");
        requireRule(!preference || get<Value::Array>(preference), identifierRule);
        std::pmr::vector<std::pmr::string> preferred(memory);
        for (const auto &key : items(preference))
            preferred.emplace_back(requireNormalized(&key));

        const auto canonical = aliases.canon(subject);
        KeyIds candidates(memory);
        auto bestRank = ranks.size();
        const auto [first, last] = graph.links("identified-by");
        for (const auto &[relation, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            if (aliases.canon(key->fields[0]) != canonical || graph.link(*key).state != LinkState::Accepted)
                continue;
            const auto rank = ranks.find(identifierNamespace(key->fields[2]));
            if (rank == ranks.end() || rank->second > bestRank)
                continue;
            if (rank->second < bestRank) {
                candidates.clear();
                bestRank = rank->second;
            }
            addHeads(candidates[key->fields[2]], *key);
        }
        const auto explicitKey = std::ranges::find_if(preferred, [&](const auto &key) { return candidates.contains(key); });
        std::string_view chosen;
        if (explicitKey != preferred.end())
            chosen = *explicitKey;
        else if (candidates.size() == 1)
            chosen = candidates.begin()->first;
        if (!chosen.empty()) {
            const auto found = findMatches(chosen, false);
            if (found.matches.size() != 1 || found.matches.begin()->first != canonical)
                chosen = {};
        }

        ViewIdSet resolutions(memory), links(memory);
        const auto members = viewMembers(aliases, subject);
        subjectEvidence(ViewIdSet(members.begin(), members.end(), memory), [&](const Value &body) {
            if (textMember(body, "kind") == "authority-resolution/1")
                resolutions.emplace(graph.retain(textMember(body, "id")));
        });
        for (const auto &[key, ids] : candidates)
            links.insert_range(ids);
        out.literal("{\"canonical\":");
        out.text(canonical);
        out.literal(",\"state\":");
        out.text(!chosen.empty() ? "preferred" : candidates.empty() ? "assigned" : "ambiguous");
        out.literal(",\"identifier\":");
        out.optionalText(chosen);
        out.literal(",\"handle\":");
        out.text(chosen.empty() ? canonical : chosen);
        out.literal(",\"candidates\":");
        out.ids(candidates | std::views::keys);
        out.literal(",\"links\":");
        out.ids(links);
        out.literal(",\"resolutions\":");
        out.ids(resolutions);
        out.literal("}");
    }

private:
    void subjectEvidence(const ViewIdSet &subjects, const auto &visit)
    {
        const auto admitted = [&](const Value &body) {
            if (trust.admits(textMember(body, "origin")))
                visit(body);
        };
        if (holdings.indexed()) {
            for (const auto subject : subjects)
                holdings.scanAnchor(Evidence, subject, admitted);
        } else {
            holdings.scan(Evidence, [&](const Value &body) {
                if (subjects.contains(textMember(body, "subject")))
                    admitted(body);
            });
        }
    }

    void addHeads(ViewIdSet &ids, const AssertionKey &key)
    {
        for (const auto index : graph.heads(key))
            ids.emplace(graph.revision(index).id);
    }

    IdentifierLookup findMatches(std::string_view normalized, bool includeCandidates)
    {
        IdentifierLookup lookup(memory);
        const auto [first, last] = graph.links("identified-by");
        for (const auto &[relation, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            const auto [subject, name, raw] = key->fields;
            const auto state = graph.link(*key).state;
            if (state == LinkState::Inactive || (!includeCandidates && state != LinkState::Accepted))
                continue;
            if (raw != normalized) {
                const auto alternative = normalizeIdentifier(raw, false);
                if (!alternative || *alternative != normalized)
                    continue;
            }
            if (state == LinkState::Accepted) {
                auto &match = lookup.matches.try_emplace(aliases.canon(subject), memory).first->second;
                match.subjects.emplace(subject);
                addHeads(match.links, *key);
            } else {
                lookup.candidates.push_back(key);
            }
        }
        return lookup;
    }

    AdapterViewGraph &graph;
    ViewHoldings &holdings;
    const ViewTrust &trust;
    TransformContext &context;
    std::pmr::memory_resource *memory;
    const ViewAliases &aliases;
};

}

void outputIdentifierView(std::string_view name, const Value &request, const ViewTrust &trust,
    AdapterViewGraph &graph, ViewHoldings &holdings, ViewOutput &out, TransformContext &context)
{
    if (name == "identifier-lookup") {
        checkFields(request, "view|identifier|trust", requestRule);
        const auto normalized = requireNormalized(member(request, "identifier"));
        graph.loadAssertions(Link);
        graph.resolve();
        return Identifiers(graph, holdings, trust, context).outputLookup(normalized, out);
    }
    const bool preferred = name == "preferred-identifier";
    checkFields(request, preferred ? "view|subject|namespaces|prefer|trust" : "view|subject|trust", requestRule);
    const auto subject = requireId(member(request, "subject"));
    graph.loadAssertions(Link);
    graph.resolve();
    Identifiers identifiers(graph, holdings, trust, context);
    if (preferred)
        identifiers.outputPreferred(subject, request, out);
    else
        identifiers.outputSubject(subject, out);
}

}
