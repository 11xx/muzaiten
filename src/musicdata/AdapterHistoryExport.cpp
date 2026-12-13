#include "AdapterStore.h"

#include "AdapterIndex.h"
#include "RecordReferences.h"
#include "TypeId.h"

#include <algorithm>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using enum HoldingRole;
using Name = std::pmr::string;
enum class Tier { None, Support, Context, Selected };
constexpr auto missing = static_cast<std::size_t>(-1);

class HistoryExport {
public:
    HistoryExport(AdapterDatabase &db, TransformContext &owner)
        : records(&owner.memory), context(owner), nodes(&owner.memory), pending(&owner.memory),
          linkGroups(&owner.memory), audioSources(&owner.memory),
          byId(db, "SELECT h.raw FROM holdings h JOIN identities i ON i.id=h.key WHERE h.key=?1 AND i.kind=?2"),
          byAnchor(db, "SELECT h.key,h.raw FROM holding_index i JOIN holdings h USING(key) "
                       "WHERE i.anchor=?1 AND i.role=?2"),
          trackOwner(db, "SELECT owner FROM identities WHERE id=?1 AND kind='track'"),
          releaseWitnesses(db, "SELECT s.raw FROM source_records s JOIN documents d ON d.number=s.document "
                               "WHERE s.kind=4 AND s.id=?1 AND d.proposal=0 ORDER BY s.document")
    {
    }

    void collect(const ExportNames &listeners, ExportNames &histories, bool all);
    void order();
    TransformRecords records;

private:
    struct Node {
        std::size_t record = missing;
        Tier reached = Tier::None;
        Tier visited = Tier::None;
        bool inlineTrack = false;
    };

    void promote(std::string_view id, Tier tier);
    void promoteNode(std::string_view name, Node &node, Tier tier);
    void add(std::string_view id, ByteView raw, Tier tier, std::string_view expectedKind = {});
    void audio(std::string_view id);
    void indexTracks(const Value &release, std::size_t record);
    void useTrackWitness(std::string_view track, std::string_view owner);

    void neighbors(const auto &anchor, HoldingRole role, const auto &visit)
    {
        byAnchor.bind(1, anchor);
        byAnchor.bind(2, static_cast<sqlite3_int64>(role));
        while (byAnchor.next()) {
            context.checkpoint();
            std::string_view id;
            std::array<char, 1 + Digest{}.size()> anonymous{};
            if (byAnchor.isBlob(0)) {
                const auto key = byAnchor.bytes(0);
                requireRule(key.size() == Digest{}.size(), "ADAPTER-STATE");
                anonymous[0] = '#';
                std::ranges::copy(key, anonymous.begin() + 1);
                id = {anonymous.data(), anonymous.size()};
            } else {
                id = byAnchor.text(0);
            }
            visit(id, byAnchor.bytes(1));
        }
        byAnchor.reset();
    }

    void reach(const auto &anchor, HoldingRole role, Tier tier)
    {
        neighbors(anchor, role, [&](std::string_view id, ByteView raw) { add(id, raw, tier); });
    }

    void expand(std::string_view id, Node &node);

    TransformContext &context;
    std::pmr::map<Name, Node, std::less<>> nodes;
    std::pmr::vector<std::string_view> pending;
    std::pmr::set<Digest> linkGroups;
    ExportNames audioSources;
    AdapterQuery byId, byAnchor, trackOwner, releaseWitnesses;
    std::uint64_t witnessBytes = 0;
};

void HistoryExport::promoteNode(std::string_view name, Node &node, Tier tier)
{
    if (node.record != missing && tier > node.reached) {
        node.reached = tier;
        pending.push_back(name);
    }
}

void HistoryExport::promote(std::string_view id, Tier tier)
{
    const auto expected = prefix(id);
    if (id.empty() || !historyRecordKind(expected))
        return;
    if (const auto it = nodes.find(id); it != nodes.end()) {
        if (it->second.record != missing && (it->second.inlineTrack
            ? expected == "track" : recordName(records[it->second.record].kind) == expected))
            promoteNode(it->first, it->second, tier);
        return;
    }
    if (expected == "track") {
        trackOwner.bind(1, id);
        const auto owner = trackOwner.next() ? Name(trackOwner.text(0), &context.memory) : Name(&context.memory);
        trackOwner.reset();
        promote(owner, Tier::Support);
        if (!nodes.contains(id))
            useTrackWitness(id, owner);
        if (const auto it = nodes.find(id); it != nodes.end()) {
            if (it->second.record != missing && it->second.inlineTrack)
                promoteNode(it->first, it->second, tier);
            return;
        }
    } else {
        byId.bind(1, id);
        byId.bind(2, expected);
        if (byId.next())
            add(id, byId.bytes(0), tier, expected);
        byId.reset();
    }
    nodes.try_emplace(Name(id, &context.memory));
}

void HistoryExport::add(std::string_view id, ByteView raw, Tier tier, std::string_view expectedKind)
{
    const auto it = nodes.try_emplace(Name(id, &context.memory)).first;
    if (it->second.record == missing) {
        const auto [kind, body] = decodeNamed(raw, context);
        if (!expectedKind.empty())
            requireRule(recordName(kind) == expectedKind, "ADAPTER-STATE");
        it->second.record = records.size();
        records.emplace_back(kind, raw, &context.memory);
        if (kind == Release)
            indexTracks(body, it->second.record);
    }
    promoteNode(it->first, it->second, tier);
}

void HistoryExport::indexTracks(const Value &release, std::size_t record)
{
    releaseTracks(release, [&](const Value &track) {
        const auto [it, inserted] = nodes.try_emplace(Name(textMember(track, "id"), &context.memory));
        it->second.record = record;
        it->second.inlineTrack = true;
    });
}

void HistoryExport::useTrackWitness(std::string_view track, std::string_view owner)
{
    const auto found = nodes.find(owner);
    if (found == nodes.end() || found->second.record == missing)
        return;
    auto &node = found->second;
    auto &record = records[node.record];
    auto [kind, held] = decodeNamed(record.bytes, context);
    ExportNames required(&context.memory);
    required.emplace(track);
    releaseTracks(held, [&](const Value &existing) {
        const auto id = textMember(existing, "id");
        if (nodes.find(id)->second.reached != Tier::None)
            required.emplace(id);
    });

    releaseWitnesses.bind(1, owner);
    while (releaseWitnesses.next()) {
        context.checkpoint();
        const auto raw = releaseWitnesses.bytes(0);
        const auto limit = context.options.reader.structure.decodedBudget.value();
        requireRule(raw.size() <= limit - witnessBytes, "RESOURCE-REFUSED");
        witnessBytes += raw.size();
        auto [sourceKind, source] = decodeNamed(raw, context);
        std::size_t matched = 0;
        releaseTracks(source, [&](const Value &candidate) {
            matched += required.contains(textMember(candidate, "id"));
        });
        if (matched != required.size())
            continue;

        // Inline tracks belong to an observed media layout. Keep every track
        // already reached on its own and use a stored layout that closes the new reference.
        releaseTracks(held, [&](const Value &existing) {
            const auto it = nodes.find(textMember(existing, "id"));
            if (it->second.reached == Tier::None)
                nodes.erase(it);
        });
        setMember(held, "media", std::move(*editMember(source, "media")));
        record.replace(encodeNamed(kind, held));
        indexTracks(held, node.record);
        node.visited = Tier::None;
        pending.push_back(found->first);
        break;
    }
    releaseWitnesses.reset();
}

void HistoryExport::audio(std::string_view id)
{
    if (!id.empty() && audioSources.emplace(id).second)
        reach(id, AudioObservation, Tier::Context);
}

void HistoryExport::expand(std::string_view id, Node &node)
{
    if (node.reached == node.visited)
        return;
    const auto prior = std::exchange(node.visited, node.reached);
    const auto tier = node.visited;
    const auto [kind, body] = decodeNamed(records[node.record].bytes, context);
    if (node.inlineTrack) {
        promote(textMember(body, "id"), tier);
    } else if (prior == Tier::None) {
        recordReferences(Carrier::Mhm, kind, body, [&](std::string_view target, ReferenceSlot slot) {
            if (slot != ReferenceSlot::Alias)
                promote(target, Tier::Support);
        });
        if (kind == Link || kind == Annotation)
            for (const auto &cite : items(member(body, "cites"))) {
                const auto target = asText(cite);
                if (oneOf(prefix(target), "link|evidence"))
                    promote(target, Tier::Support);
            }
        if (kind == Link) {
            const auto key = linkKey(body);
            if (linkGroups.insert(key).second)
                reach(key, LinkRevision, Tier::Support);
        }
    }

    if (tier >= Tier::Context && prior < Tier::Context && (node.inlineTrack || catalogueEntity(recordName(kind)))) {
        reach(id, ContextDependent, Tier::Context);
        if (kind == Listing)
            audio(id);
        if (kind == Release && !node.inlineTrack)
            recordReferences(Carrier::Mhm, kind, body, [&](std::string_view target, ReferenceSlot) {
                promote(target, Tier::Context);
            });
    }
    if (tier >= Tier::Context && prior < Tier::Context && !textMember(body, "id").empty())
        reach(id, ExtensionAbout, Tier::Selected);
    if (tier != Tier::Selected)
        return;

    if (!textMember(body, "id").empty())
        reach(id, SelectedDependent, Tier::Selected);
    if (kind == Listen) {
        promote(textMember(body, "recording"), Tier::Context);
        const auto *source = member(body, "source");
        for (const auto slot : {"file", "listing"})
            audio(text(member(source, slot)));
    } else if (kind == Annotation) {
        const auto subject = textMember(body, "subject");
        if (prefix(subject) == "mark")
            promote(subject, Tier::Selected);
        else if (catalogueEntity(prefix(subject)))
            promote(subject, Tier::Context);
    } else if (kind == Mark) {
        const auto subject = textMember(body, "subject");
        if (catalogueEntity(prefix(subject)))
            promote(subject, Tier::Context);
    } else if (kind == Link && textMember(body, "relation") == "listen-of") {
        promote(textMember(body, "to"), Tier::Context);
    }
}

void HistoryExport::collect(const ExportNames &listeners, ExportNames &histories, bool all)
{
    for (const auto &listener : listeners) {
        context.checkpoint();
        if (all)
            neighbors(listener, OwnedHistory, [&](std::string_view id, ByteView raw) {
                histories.emplace(id);
                add(id, raw, Tier::Selected);
            });
        reach(listener, AnnotationOf, Tier::Selected);
        reach(listener, ListenerAlias, Tier::Selected);
    }
    for (const auto &history : histories) {
        context.checkpoint();
        promote(history, Tier::Selected);
        reach(history, ListenIn, Tier::Selected);
    }
    while (!pending.empty()) {
        context.checkpoint();
        const auto id = pending.back();
        pending.pop_back();
        expand(id, nodes.find(id)->second);
    }
}

void HistoryExport::order()
{
    std::pmr::vector<std::size_t> ordered(&context.memory);
    ordered.reserve(records.size());
    for (const auto &[id, node] : nodes) {
        if (node.record != missing && !node.inlineTrack)
            ordered.push_back(node.record);
    }
    std::pmr::vector<std::size_t> ranks(&context.memory);
    ranks.resize(records.size());
    for (std::size_t i = 0; i < ordered.size(); ++i)
        ranks[ordered[i]] = i;
    std::ranges::sort(ordered, {}, [&](std::size_t index) { return std::pair{records[index].kind, ranks[index]}; });
    TransformRecords sorted(&context.memory);
    sorted.reserve(records.size());
    for (const auto index : ordered)
        sorted.push_back(std::move(records[index]));
    records.swap(sorted);
    sortExtensions(records, context);
}

ExportNames selectionNames(const std::vector<std::string> &ids, std::string_view kind, TransformContext &context)
{
    ExportNames result(&context.memory);
    for (const auto &id : ids) {
        context.checkpoint();
        requireRule(TypeId::parse(id).prefix == kind && result.emplace(id).second, "ADAPTER-SELECTION");
    }
    return result;
}

}

TransformReport exportAdapterHistory(const std::filesystem::path &state, const HistorySelection &selection,
    const std::filesystem::path &output, std::optional<SharingOptions> sharing, const AdapterOptions &options)
{
    auto settings = options.io;
    auto &decoded = settings.reader.structure.decodedBudget;
    decoded = std::min(decoded.value_or(options.decodedBytes), options.decodedBytes);
    TransformContext context(settings);
    const auto listeners = selectionNames(selection.listeners, "listener", context);
    auto histories = selection.histories ? selectionNames(*selection.histories, "history", context)
                                         : ExportNames(&context.memory);
    AdapterDatabase db(state, context);
    ensureHoldingIndex(db, context);
    AdapterTransaction transaction(db);
    HistoryExport selected(db, context);
    selected.collect(listeners, histories, !selection.histories);
    auto known = sharing ? knownPrivateOrigins(db, Carrier::Mhm, selected.records, context)
                         : ExportNames(&context.memory);
    transaction.commit();

    selected.order();
    auto header = object();
    setMember(header, "format", stringValue("mhm"));
    setMember(header, "version", Value{std::uint64_t{1}});
    setMember(header, "draft", Value{std::uint64_t{5}});
    setMember(header, "profile", stringValue("private"));
    setMember(header, "generation", stringValue(TypeId::mint("generation").format()));
    setMember(header, "selection", historyScope(listeners, histories));
    describePrivateHistory(header, selected.records, context);
    if (sharing)
        projectSharingRecords(Carrier::Mhm, header, selected.records, *sharing, known, context);
    writeCheckedDocument(Carrier::Mhm, header, selected.records, output, context, sharing.has_value());
    return context.result();
}

}
