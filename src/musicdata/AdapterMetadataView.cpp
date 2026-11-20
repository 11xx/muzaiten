#include "AdapterViewInternal.h"

#include <limits>
#include <tuple>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
constexpr auto metadataRule = "METADATA-QUERY";

struct Source {
    std::string_view kind, service, item, key;
    auto operator<=>(const Source &) const = default;
};

Source privateSource(const Value &value)
{
    for (const std::string_view kind : {"file", "listing", "key"}) {
        if (const auto *field = member(value, kind))
            return {kind, {}, {}, text(field)};
    }
    throw CodecError(metadataRule);
}

Source catalogueSource(const Value &value)
{
    return {"catalogue", textMember(value, "service"), textMember(value, "item"), textMember(value, "key")};
}

Source readSource(const Value &body)
{
    if (member(body, "service")) {
        checkFields(body, "service|item|key", metadataRule);
        const auto source = catalogueSource(body);
        requireRule(!source.key.empty() && (!member(body, "item") || !source.item.empty())
            && isCatalogueSource(source.service, source.item), metadataRule);
        return source;
    }
    checkFields(body, "file|listing|key", metadataRule);
    requireRule(std::get<Value::Map>(body.data).size() == 1, metadataRule);
    const auto source = privateSource(body);
    requireRule(!source.key.empty(), metadataRule);
    if (source.kind != "key")
        requireId(member(body, source.kind), source.kind, metadataRule);
    return source;
}

struct ObservationField {
    ObservationField(std::string_view revision, ViewTime time, const Value &value,
        std::pmr::memory_resource *memory)
        : id(revision), at(time), bytes(memory)
    {
        const auto encoded = encodeRecord(value);
        bytes.assign(encoded.begin(), encoded.end());
    }

    std::string_view id;
    ViewTime at;
    std::pmr::vector<std::uint8_t> bytes;
};

using Priorities = std::pmr::map<Source, std::size_t>;

struct SelectedField {
    explicit SelectedField(std::pmr::memory_resource *memory) : atRank(memory) {}
    void consider(std::size_t nextRank, const ObservationField &candidate)
    {
        if (nextRank > rank)
            return;
        if (nextRank < rank) {
            rank = nextRank;
            atRank.clear();
            winner = nullptr;
            conflict = false;
        }
        atRank.push_back(candidate.id);
        conflict |= winner && winner->bytes != candidate.bytes;
        if (!winner || std::tie(candidate.at, candidate.id) > std::tie(winner->at, winner->id))
            winner = &candidate;
    }

    std::size_t rank = std::numeric_limits<std::size_t>::max();
    ViewIds atRank;
    const ObservationField *winner = nullptr;
    bool conflict = false;
};

class Metadata {
public:
    Metadata(AdapterViewGraph &view, ViewHoldings &store, const ViewTrust &policy, TransformContext &owner)
        : graph(view), holdings(store), trust(policy), context(owner), memory(&owner.memory),
          observations(memory), current(memory) {}

    void output(std::string_view subject, const Priorities &priorities, ViewOutput &out)
    {
        const auto type = prefix(subject);
        const auto &aliases = graph.aliases("same-as");
        const auto canonical = aliases.canon(subject);
        const auto members = viewMembers(aliases, subject);
        if (holdings.indexed()) {
            for (const auto member : members)
                holdings.scanAnchor(Evidence, member, [&](const Value &body) { observe(body); });
        } else {
            holdings.scan(Evidence, [&](const Value &body) {
                if (std::ranges::binary_search(members, textMember(body, "subject")))
                    observe(body);
            });
        }

        std::pmr::map<std::string_view, SelectedField> selected(memory);
        for (const auto &[key, observation] : current) {
            context.checkpoint();
            const auto &[field, source] = key;
            const auto priority = priorities.find(source);
            const auto rank = priority == priorities.end() ? priorities.size() : priority->second;
            selected.try_emplace(field, memory).first->second.consider(rank, observation);
        }

        auto heldId = canonical;
        auto held = holdings.findEntity(canonical);
        if (!held) {
            for (const auto member : members) {
                if (member != canonical && (held = holdings.findEntity(member))) {
                    heldId = member;
                    break;
                }
            }
        }
        std::pmr::map<std::string_view, const Value *> fallback(memory);
        if (held) {
            for (const auto &[name, value] : std::get<Value::Map>(held->data)) {
                const auto field = asText(name);
                if (isMetadataField(type, field) && field != "identifiers" && !selected.contains(field)
                    && !std::holds_alternative<std::monostate>(value.data) && !marked(&value))
                    fallback.emplace(field, &value);
            }
        }

        out.literal("{\"canonical\":");
        out.text(canonical);
        out.literal(",\"fields\":{");
        std::string_view separator;
        for (const auto &[field, result] : selected) {
            context.checkpoint();
            fieldName(out, separator, field);
            const auto value = decodeRecord(result.winner->bytes, context.options.reader.structure.recordValueBudget);
            out.value(&value, 2);
        }
        for (const auto &[field, value] : fallback) {
            fieldName(out, separator, field);
            out.value(value, 2);
        }

        out.literal("},\"basis\":{");
        separator = {};
        for (const auto &[field, result] : selected)
            outputBasis(out, separator, field, "observation", result.winner->id);
        for (const auto &[field, value] : fallback)
            outputBasis(out, separator, field, "entity", heldId);

        out.literal("},\"conflicts\":{");
        separator = {};
        for (auto &[field, result] : selected) {
            if (result.conflict) {
                fieldName(out, separator, field);
                std::ranges::sort(result.atRank);
                out.ids(result.atRank);
            }
        }
        out.literal("},\"observations\":");
        out.ids(observations);
        out.literal("}");
    }

private:
    void observe(const Value &body)
    {
        if (!isMetadataObservation(body) || !trust.admits(textMember(body, "origin")))
            return;
        const auto id = graph.retain(textMember(body, "id"));
        observations.emplace(id);
        const auto at = ViewTime::read(member(body, "at"));
        const auto &value = *member(body, "value");
        const auto source = textMember(body, "kind") == "catalogue-metadata/1" ? catalogueSource(value)
            : privateSource(*member(value, "source"));
        const Source lineage{source.kind, graph.retain(source.service), graph.retain(source.item),
            graph.retain(source.key)};
        for (const auto &[name, field] : std::get<Value::Map>(member(value, "fields")->data)) {
            context.checkpoint();
            const auto fieldName = asText(name);
            if (fieldName == "identifiers" || marked(&field))
                continue;
            const auto key = std::pair(graph.retain(fieldName), lineage);
            const auto found = current.find(key);
            if (found == current.end()) {
                current.try_emplace(key, id, at, field, memory);
            } else if (std::tie(at, id) > std::tie(found->second.at, found->second.id)) {
                found->second = ObservationField(id, at, field, memory);
            }
        }
    }

    static void fieldName(ViewOutput &out, std::string_view &separator, std::string_view name)
    {
        out.literal(separator);
        out.text(name);
        out.literal(":");
        separator = ",";
    }

    static void outputBasis(ViewOutput &out, std::string_view &separator,
        std::string_view name, std::string_view kind, std::string_view id)
    {
        fieldName(out, separator, name);
        out.literal("{\"kind\":");
        out.text(kind);
        out.literal(",\"id\":");
        out.text(id);
        out.literal("}");
    }

    AdapterViewGraph &graph;
    ViewHoldings &holdings;
    const ViewTrust &trust;
    TransformContext &context;
    std::pmr::memory_resource *memory;
    ViewIdSet observations;
    std::pmr::map<std::pair<std::string_view, Source>, ObservationField> current;
};

}

void outputMetadataView(const Value &request, const ViewTrust &trust,
    AdapterViewGraph &graph, ViewHoldings &holdings, ViewOutput &out, TransformContext &context)
{
    checkFields(request, "view|subject|sources|trust", requestRule);
    const auto subject = requireId(member(request, "subject"), {}, metadataRule);
    requireRule(oneOf(prefix(subject), "artist|work|release_group|release|recording|track"), metadataRule);
    const auto *sources = member(request, "sources");
    requireRule(!sources || get<Value::Array>(sources), metadataRule);
    Priorities priorities(&context.memory);
    for (const auto &source : items(sources))
        priorities.try_emplace(readSource(source), priorities.size());
    graph.loadCatalogueComponent(subject);
    graph.resolve();
    Metadata(graph, holdings, trust, context).output(subject, priorities, out);
}

}
