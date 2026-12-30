#include "DocumentTransform.h"

#include "RecordReferences.h"
#include "SharingProjection.h"
#include "TransformRecords.h"
#include "TypeId.h"

#include <algorithm>
#include <set>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using Name = std::pmr::string;

unsigned protection(const Value &value)
{
    const auto label = text(std::get<Tag>(value.data).item.get());
    if (label == "private")
        return 3;
    if (label == "personal")
        return 2;
    return label == "unclassified" ? 1 : 0;
}

void joinImmutable(RecordKind kind, Value &held, Value &incoming, std::string_view container = {})
{
    for (auto &[key, value] : std::get<Value::Map>(incoming.data)) {
        const auto name = asText(key);
        auto *previous = editMember(held, name);
        requireRule(previous != nullptr, "ID-DUP"); // The strict chain checked the member set.
        if ((name == "attribution" || (kind == Mark && name == "span"))
            && container.empty() && get<Value::Map>(previous) && get<Value::Map>(&value)) {
            joinImmutable(kind, *previous, value, name);
        } else {
            const auto path = container.empty() ? std::string(name) : std::string(container) + "." + std::string(name);
            if (markableMember(recordName(kind), path) && marked(previous)
                && (!marked(&value) || protection(value) > protection(*previous)))
                *previous = std::move(value);
        }
    }
}

void appendClaim(TransformRecords &claims, std::pmr::set<Digest> &known, std::string_view identity,
    std::string_view field, Value &value, TransformContext &context)
{
    Sha256 signature;
    signature.addText(identity);
    signature.addText(field);
    signature.add(valueDigest(value));
    if (!known.insert(signature.finish()).second)
        return;
    auto claim = object();
    setMember(claim, "member", stringValue(field));
    setMember(claim, "value", std::move(value));
    auto evidence = object();
    setMember(evidence, "id", stringValue(TypeId::mint("evidence").format()));
    setMember(evidence, "subject", stringValue(identity));
    setMember(evidence, "kind", stringValue("claim/1"));
    setMember(evidence, "value", std::move(claim));
    setMember(evidence, "attribution", object());
    setMember(evidence, "method", stringValue("import"));
    setMember(evidence, "at", Value{std::uint64_t{0}});
    claims.emplace_back(Evidence, encodeNamed(Evidence, evidence), &context.memory);
}

bool addsTracks(const Value &held, const Value &incoming)
{
    std::set<std::string_view> heldTracks, incomingTracks;
    releaseTracks(held, [&](const Value &track) { heldTracks.insert(textMember(track, "id")); });
    releaseTracks(incoming, [&](const Value &track) { incomingTracks.insert(textMember(track, "id")); });
    return incomingTracks.size() > heldTracks.size() && std::ranges::includes(incomingTracks, heldTracks);
}

// Apply chain order to shared holdings. Immutable copies join disclosure
// markers. Later conflicting entity facts are observations of the same ID.
void joinHoldings(TransformRecords &records, TransformContext &context)
{
    std::pmr::map<Name, std::size_t, std::less<>> byId(&context.memory);
    std::pmr::set<ByteView, decltype([](ByteView a, ByteView b) {
        return std::ranges::lexicographical_compare(a, b);
    })> anonymous(&context.memory);
    std::pmr::set<Digest> knownClaims(&context.memory);
    const auto rememberClaims = [&](const Value &body) {
        if (textMember(body, "kind") == "claim/1") {
            const auto &claim = *member(body, "value");
            Sha256 signature;
            signature.addText(textMember(body, "subject"));
            signature.addText(textMember(claim, "member"));
            signature.add(valueDigest(*member(claim, "value")));
            knownClaims.insert(signature.finish());
        }
    };
    for (const auto &record : records) {
        context.checkpoint();
        if (record.kind == Evidence)
            rememberClaims(decodeNamed(record.bytes, context).second);
    }
    TransformRecords retained(&context.memory), claims(&context.memory);
    for (auto &record : records) {
        context.checkpoint();
        auto [kind, body] = decodeNamed(record.bytes, context);
        const auto id = textMember(body, "id");
        if (id.empty()) {
            if (anonymous.emplace(record.bytes).second)
                retained.push_back(std::move(record));
            continue;
        }
        const auto [position, inserted] = byId.try_emplace(Name(id, &context.memory), retained.size());
        if (inserted) {
            retained.push_back(std::move(record));
            continue;
        }
        auto &previous = retained[position->second];
        if (previous.bytes == record.bytes)
            continue;
        auto [oldKind, old] = decodeNamed(previous.bytes, context);
        if (kind == Mark || kind == History || kind == Listen || kind == Annotation
            || kind == Link || kind == Evidence || kind == Ext) {
            joinImmutable(kind, old, body);
        } else {
            for (auto &[key, value] : std::get<Value::Map>(body.data)) {
                const auto field = asText(key);
                if (field == "id" || marked(&value) || std::holds_alternative<std::monostate>(value.data))
                    continue;
                const auto *held = member(old, field);
                if (!held || marked(held) || std::holds_alternative<std::monostate>(held->data))
                    setMember(old, field, std::move(value));
                else if (valueDigest(*held) != valueDigest(value)) {
                    // Tracks are held only inside their release. A list that keeps
                    // every held track and adds more has to stay in the body, or
                    // records about an added track lose their target.
                    if (kind == Release && field == "media" && addsTracks(old, body))
                        std::swap(*editMember(old, field), value);
                    appendClaim(claims, knownClaims, id, field, value, context);
                }
            }
        }
        previous.replace(encodeNamed(oldKind, old));
    }
    retained.insert(retained.end(), std::make_move_iterator(claims.begin()), std::make_move_iterator(claims.end()));
    records.swap(retained);
}

using Index = std::pmr::multimap<Name, std::size_t, std::less<>>;

bool sourceRelation(std::string_view relation)
{
    return oneOf(relation, "listing-of|file-of|plays-recording");
}

void insertAcceptedSources(const TransformRecords &records, Index &edges, TransformContext &context)
{
    std::pmr::vector<ByteView> links(&context.memory);
    std::pmr::vector<std::size_t> indices(&context.memory);
    for (std::size_t i = 0; i < records.size(); ++i) {
        context.checkpoint();
        if (records[i].kind != Link)
            continue;
        const auto [kind, body] = decodeNamed(records[i].bytes, context);
        if (sourceRelation(textMember(body, "relation"))) {
            links.emplace_back(records[i].bytes);
            indices.push_back(i);
        }
    }
    std::pmr::vector<std::uint8_t> heads(links.size(), &context.memory);
    selectLinkHeads(context.options.reader, links, heads, [&] { context.checkpoint(); });
    using Key = std::tuple<Name, Name, Name>;
    struct State { bool accepted; std::size_t link; };
    std::pmr::map<Key, State> states(&context.memory);
    for (std::size_t i = 0; i < links.size(); ++i) {
        context.checkpoint();
        if (!heads[i])
            continue;
        const auto [kind, body] = decodeNamed(links[i], context);
        Key key{Name(textMember(body, "from"), &context.memory),
            Name(textMember(body, "relation"), &context.memory), Name(textMember(body, "to"), &context.memory)};
        const bool accepted = textMember(body, "state") == "accepted";
        auto [entry, fresh] = states.try_emplace(std::move(key), State{accepted, indices[i]});
        entry->second.accepted &= accepted;
    }
    for (const auto &[key, state] : states) {
        if (state.accepted) {
            const auto &target = std::get<2>(key);
            if (oneOf(prefix(target), "recording|track"))
                edges.emplace(Name(target, &context.memory), state.link);
        }
    }
}

void walkSection(CapturedDocument &document, const Value &section, TransformContext &context)
{
    auto &records = document.shared;
    Index edges(&context.memory);
    std::pmr::set<Name, std::less<>> identities(&context.memory), reached(&context.memory);
    std::pmr::vector<std::string_view> pending(&context.memory);
    const auto addEdge = [&](std::string_view id, std::size_t index) {
        if (!id.empty())
            edges.emplace(Name(id, &context.memory), index);
    };
    const auto identify = [&](std::string_view id) {
        if (!id.empty())
            identities.emplace(Name(id, &context.memory));
    };
    const auto reach = [&](std::string_view id) {
        if (id.empty())
            return;
        const auto [entry, added] = reached.emplace(Name(id, &context.memory));
        if (added)
            pending.emplace_back(*entry);
    };
    const auto refs = [&](RecordKind kind, const Value &body) {
        recordReferences(Carrier::Mlb, kind, body, [&](std::string_view id, ReferenceSlot slot) {
            if (slot != ReferenceSlot::Alias)
                reach(id);
        });
        if (kind == Link && textMember(body, "relation") == "similar-cover")
            for (const auto &cite : items(member(body, "cites")))
                reach(asText(cite));
    };

    std::pmr::set<Name, std::less<>> annotated(&context.memory);
    for (const auto &record : records) {
        context.checkpoint();
        if (record.kind == Annotation) {
            const auto [kind, body] = decodeNamed(record.bytes, context);
            const auto subject = textMember(body, "subject");
            if (!subject.empty())
                annotated.emplace(Name(subject, &context.memory));
        }
    }
    for (std::size_t i = 0; i < records.size(); ++i) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(records[i].bytes, context);
        const auto id = textMember(body, "id");
        identify(id);
        addEdge(id, i);
        if (kind == Evidence || kind == Annotation)
            addEdge(textMember(body, "subject"), i);
        if (kind == Mark && annotated.contains(id))
            addEdge(textMember(body, "subject"), i);
        if (kind == Link) {
            addEdge(textMember(body, "from"), i);
            if (privateDerived(body))
                addEdge(textMember(body, "private_derived"), i);
        }
        if (kind == Ext)
            for (const auto &about : items(member(body, "about")))
                addEdge(asText(about), i);
        if (kind == Release)
            releaseTracks(body, [&](const Value &track) {
                const auto trackId = textMember(track, "id");
                identify(trackId);
                addEdge(trackId, i);
            });
    }
    insertAcceptedSources(records, edges, context);

    const auto playlist = textMember(section, "playlist");
    identify(playlist);
    reach(playlist);
    for (const auto &record : document.places) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(record.bytes, context);
        const auto seed = [&](std::string_view id) {
            identify(id);
            reach(id);
        };
        seed(textMember(body, "id"));
        if (kind == Trace) {
            for (const auto &episode : items(member(body, "episodes")))
                seed(textMember(episode, "id"));
        }
        refs(kind, body);
    }
    std::pmr::vector<bool> chosen(records.size(), false, &context.memory);
    while (!pending.empty()) {
        context.checkpoint();
        const auto current = pending.back();
        pending.pop_back();
        requireRule(identities.contains(current), "MLB-EXTRACT");
        const auto [start, end] = edges.equal_range(current);
        for (auto it = start; it != end; ++it) {
            context.checkpoint();
            const auto index = it->second;
            if (chosen[index])
                continue;
            chosen[index] = true;
            const auto [kind, body] = decodeNamed(records[index].bytes, context);
            requireRule(!oneOf(recordName(kind), "collection|member|history|listen"), "MLB-EXTRACT");
            reach(textMember(body, "id"));
            if (kind == Release)
                releaseTracks(body, [&](const Value &track) { reach(textMember(track, "id")); });
            refs(kind, body);
        }
    }
    std::size_t index = 0;
    std::erase_if(records, [&](const TransformRecord &) { return !chosen[index++]; });
}

void orderExtract(CapturedDocument &document, TransformContext &context)
{
    auto &records = document.shared;
    // Identity order applies to shared records. Section records already
    // carry saved order and precede the extension suffix in MZT.
    struct Key { std::size_t index; RecordKind kind; Name id; };
    std::pmr::vector<Key> order(&context.memory);
    order.reserve(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(records[i].bytes, context);
        order.push_back({i, kind, Name(textMember(body, "id"), &context.memory)});
    }
    std::ranges::sort(order, [](const Key &a, const Key &b) {
        return std::tie(a.kind, a.id, a.index) < std::tie(b.kind, b.id, b.index);
    });
    TransformRecords ordered(&context.memory);
    ordered.reserve(records.size() + document.places.size());
    auto next = order.begin();
    while (next != order.end() && next->kind != Ext)
        ordered.push_back(std::move(records[(next++)->index]));
    ordered.insert(ordered.end(), std::make_move_iterator(document.places.begin()),
        std::make_move_iterator(document.places.end()));
    while (next != order.end())
        ordered.push_back(std::move(records[(next++)->index]));
    records.swap(ordered);
    sortExtensions(records, context);
}

}

TransformReport extractPlaylistSection(const std::filesystem::path &input, std::string_view playlist,
    const std::filesystem::path &destination, const TransformOptions &options,
    std::span<const std::filesystem::path> ancestors)
try {
    requireRule(TypeId::parse(playlist).prefix == "playlist", "MLB-EXTRACT");
    TransformContext context(options);
    CapturedDocument document(context, playlist);
    (void)TransformInput(context).read(input, ancestors, &document, true);
    requireRule(!document.section.empty(), "MLB-EXTRACT");
    auto [sectionKind, header] = decodeNamed(document.section, context);
    const auto *retired = get<bool>(member(header, "retired"));
    requireRule(!retired || !*retired, "MLB-EXTRACT");
    const auto &times = document.sectionTimes.at(valueDigest(*member(header, "revision")));
    constexpr std::array keys{"created_at", "updated_at"};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (times[i])
            setMember(header, keys[i], Value{*times[i]});
    }
    eraseMember(header, "retired");

    joinHoldings(document.shared, context);
    walkSection(document, header, context);
    orderExtract(document, context);

    auto [headerKind, bundleHeader] = decodeNamed(document.header, context);
    for (const auto field : {"version", "draft", "profile", "origin", "projection", "requires"}) {
        if (auto *value = editMember(bundleHeader, field))
            setMember(header, field, std::move(*value));
    }
    setMember(header, "format", stringValue("mzt"));
    if (textMember(header, "profile") == "sharing")
        redactSharingExtract(header, document.shared, context);
    writeCheckedDocument(Carrier::Mzt, header, document.shared, destination, context, true);
    return context.result();
} catch (const std::bad_alloc &) {
    throw CodecError("RESOURCE-REFUSED");
} catch (const std::system_error &) {
    throw CodecError("TRANSFORM-IO");
}

}
