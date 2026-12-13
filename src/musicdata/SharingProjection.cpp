#include "DocumentTransform.h"

#include "RecordReferences.h"
#include "SharingProjection.h"

#include <algorithm>
#include <array>
#include <unordered_map>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using Names = ExportNames;
using IdentityIndex = std::pmr::unordered_map<std::string_view, std::size_t>;
constexpr auto missing = static_cast<std::size_t>(-1);

void addName(Names &names, std::string_view id, TransformContext &context)
{
    if (!id.empty())
        names.emplace(std::pmr::string(id, &context.memory));
}

Names derivedIdentities(const TransformRecords &records, TransformContext &context)
{
    Names names(&context.memory);
    for (const auto &record : records) {
        context.checkpoint();
        if (record.kind == Link) {
            const auto [kind, body] = decodeNamed(record.bytes, context);
            if (privateDerived(body))
                addName(names, textMember(body, "private_derived"), context);
        }
    }
    return names;
}

bool containsName(const Value *list, std::string_view id)
{
    const auto &values = items(list);
    return std::ranges::binary_search(values, id, {}, asText);
}

void admitRecords(TransformRecords &records, Value &header, Carrier carrier, SharePolicy policy,
    const Names &derived, TransformContext &context)
{
    const auto *selection = member(member(header, "selection"), "histories");
    const auto profile = context.options.reader.structure.profile;
    bool hasSources = carrier == Carrier::Mzt && get<Value::Array>(member(header, "sources")) != nullptr;
    std::erase_if(records, [&](TransformRecord &record) {
        context.checkpoint();
        auto [kind, body] = decodeNamed(record.bytes, context);
        const auto omit = [&] {
            ++context.report.omittedRecords;
            return true;
        };
        if (carrier != Carrier::Mhm && kind >= Former && kind <= Binding)
            return omit();
        if (kind == Section) eraseMember(body, "history");
        if (!redactSharing(kind, body, carrier, profile, policy)) {
            requireRule(kind != Section && kind != Occurrence, "PRIV-SHARING-ORDER");
            return omit();
        }
        if (kind == Section)
            hasSources = get<Value::Array>(member(body, "sources")) != nullptr;
        if (derived.contains(textMember(body, "recording"))) {
            if (kind == Occurrence || (kind == Listen && (carrier == Carrier::Mlb
                    || containsName(selection, textMember(body, "history")))))
                throw CodecError("PRIV-SHARING-PRIVATE-DERIVED");
            if (kind == Listen)
                setMember(body, "recording", withholding("private"));
        }
        if (derived.contains(textMember(body, "id")))
            return omit();
        bool usesDerived = false;
        if (kind == Release)
            releaseTracks(body, [&](const Value &track) { usesDerived |= derived.contains(textMember(track, "id")); });
        recordReferences(carrier, kind, body, [&](std::string_view id, ReferenceSlot) {
            usesDerived |= derived.contains(id);
        });
        if (usesDerived) {
            requireRule(kind != Occurrence, "PRIV-SHARING-ORDER");
            return omit();
        }

        if (kind == Occurrence && !hasSources) {
            if (auto *source = editMember(body, "source"); get<Value::Map>(source))
                eraseMember(*source, "source");
        }
        auto encoded = encodeNamed(kind, body);
        if (kind == Occurrence && !std::ranges::equal(encoded, record.bytes))
            context.report.playlistFieldsWithheld = true;
        record.replace(encoded);
        return false;
    });
}

// Missing required targets invalidate their dependents. An alias in MZT needs
// at least one carried endpoint; MHM does not follow either endpoint.
class ProjectionClosure {
public:
    ProjectionClosure(Carrier format, const Value &header, const TransformRecords &records, TransformContext &owner,
        bool strict = false)
        : context(owner), carrier(format), playlist(textMember(header, "playlist")),
          names(&owner.memory), identities(&owner.memory), entries(records.size(), &owner.memory),
          edges(&owner.memory), queue(&owner.memory)
    {
        for (std::size_t i = 0; i < records.size(); ++i) {
            context.checkpoint();
            const auto [kind, body] = decodeNamed(records[i].bytes, context);
            identify(textMember(body, kind == Section ? "playlist" : "id"), i);
            if (kind == Mark)
                entries[i].isMark = true;
            if (kind == Release)
                releaseTracks(body, [&](const Value &track) { identify(textMember(track, "id"), i); });
            if (kind == Trace)
                for (const auto &episode : items(member(body, "episodes")))
                    identify(textMember(episode, "id"), i);
        }
        for (std::size_t i = 0; i < records.size(); ++i) {
            context.checkpoint();
            const auto [kind, body] = decodeNamed(records[i].bytes, context);
            const auto required = [&](std::string_view id) {
                const auto target = index(id);
                if (target == missing)
                    discard(i);
                else
                    addDependency(target, i, EdgeKind::Required);
            };
            recordReferences(carrier, kind, body, [&](std::string_view id, ReferenceSlot slot) {
                if (slot != ReferenceSlot::Alias && (strict || slot == ReferenceSlot::Required) && mustCarry(id)) {
                    required(id);
                } else if (slot == ReferenceSlot::Alias && carrier == Carrier::Mzt) {
                    entries[i].alias = true;
                    if (id == playlist) {
                        ++entries[i].endpoints;
                    } else if (const auto target = index(id); target != missing) {
                        ++entries[i].endpoints;
                        addDependency(target, i, EdgeKind::Alias);
                    }
                }
            });
            if (!strict && kind == Annotation) {
                if (const auto target = index(textMember(body, "subject")); target != missing && entries[target].isMark) {
                    ++entries[target].annotators;
                    addDependency(i, target, EdgeKind::Annotator);
                }
            }
            if (kind == Link && textMember(body, "relation") == "similar-cover")
                for (const auto &cite : items(member(body, "cites")))
                    required(asText(cite));
            if (strict && kind == Ext && items(member(body, "about")).empty())
                discard(i);
            if (entries[i].alias && entries[i].endpoints == 0)
                discard(i);
        }
        if (!strict) {
            for (std::size_t i = 0; i < records.size(); ++i)
                if (entries[i].isMark && entries[i].annotators == 0)
                    discard(i);
        }
        while (!queue.empty()) {
            context.checkpoint();
            auto removed = queue.back();
            queue.pop_back();
            for (auto edge = entries[removed].first; edge != missing; edge = edges[edge].next) {
                const auto &entry = edges[edge];
                if (entry.kind == EdgeKind::Required
                    || (entry.kind == EdgeKind::Alias && --entries[entry.dependent].endpoints == 0)
                    || (entry.kind == EdgeKind::Annotator && --entries[entry.dependent].annotators == 0))
                    discard(entry.dependent);
            }
        }
    }

    bool keeps(std::size_t i) const { return !entries[i].discarded; }

    void redactMissing(RecordKind kind, Value &body) const
    {
        std::array<bool, static_cast<std::size_t>(ReferenceSlot::MarkSource) + 1> gone{};
        recordReferences(carrier, kind, body, [&](std::string_view id, ReferenceSlot slot) {
            if (slot != ReferenceSlot::Required && slot != ReferenceSlot::Alias && mustCarry(id)) {
                const auto target = index(id);
                if (target == missing || !keeps(target))
                    gone[static_cast<unsigned>(slot)] = true;
            }
        });
        const auto redact = [&](ReferenceSlot slot, std::string_view field, std::string_view classification) {
            if (gone[static_cast<unsigned>(slot)])
                setMember(body, field, withholding(classification));
        };
        redact(ReferenceSlot::Connection, "connection", "private");
        redact(ReferenceSlot::Binding, "bound_to", "private");
        redact(ReferenceSlot::Recording, "recording", "public");
        redact(ReferenceSlot::Source, "source", "private");
        if (gone[static_cast<unsigned>(ReferenceSlot::Attribution)])
            setMember(*editMember(body, "attribution"), "ref", withholding("private"));
        if (gone[static_cast<unsigned>(ReferenceSlot::MarkSource)])
            if (auto *span = editMember(body, "span"); get<Value::Map>(span))
                setMember(*span, "source", withholding("private"));
    }

private:
    enum class EdgeKind : std::uint8_t { Required, Alias, Annotator };
    struct Entry {
        std::size_t first = missing;
        unsigned endpoints = 0;
        unsigned annotators = 0;
        bool alias = false;
        bool isMark = false;
        bool discarded = false;
    };
    struct Edge { std::size_t next, dependent; EdgeKind kind; };

    void identify(std::string_view id, std::size_t record)
    {
        if (!id.empty()) {
            const auto [it, inserted] = names.emplace(std::pmr::string(id, &context.memory));
            identities.emplace(*it, record);
        }
    }

    std::size_t index(std::string_view id) const
    {
        const auto it = identities.find(id);
        return it == identities.end() ? missing : it->second;
    }

    bool mustCarry(std::string_view id) const
    {
        if (carrier == Carrier::Mhm)
            return historyRecordKind(prefix(id));
        if (carrier == Carrier::Mlb)
            return !oneOf(prefix(id), "listener|origin|run|edit");
        return id != playlist;
    }

    void discard(std::size_t i)
    {
        if (!std::exchange(entries[i].discarded, true))
            queue.push_back(i);
    }

    void addDependency(std::size_t target, std::size_t dependent, EdgeKind kind)
    {
        edges.push_back({std::exchange(entries[target].first, edges.size()), dependent, kind});
    }

    TransformContext &context;
    Carrier carrier;
    std::string_view playlist;
    Names names;
    IdentityIndex identities;
    std::pmr::vector<Entry> entries;
    std::pmr::vector<Edge> edges;
    std::pmr::vector<std::size_t> queue;
};

void prune(TransformRecords &records, const Value &header, Carrier carrier, TransformContext &context,
    bool strict = false, bool keepHistory = false)
{
    {
        const ProjectionClosure closure(carrier, header, records, context, strict);
        std::size_t index = 0;
        std::erase_if(records, [&](TransformRecord &record) {
            context.checkpoint();
            if (!closure.keeps(index++)) {
                requireRule((record.kind != Occurrence && record.kind != Section)
                    || (carrier != Carrier::Mlb && !strict && !keepHistory), "PLAYLIST-CLOSURE");
                requireRule((!strict && !keepHistory) || carrier != Carrier::Mzt
                    || (record.kind < Former || record.kind > Binding), "PLAYLIST-CLOSURE");
                ++context.report.omittedRecords;
                return true;
            }
            if (strict)
                return false;
            auto [kind, body] = decodeNamed(record.bytes, context);
            closure.redactMissing(kind, body);
            auto encoded = encodeNamed(kind, body);
            if (kind == Occurrence && !std::ranges::equal(encoded, record.bytes))
                context.report.playlistFieldsWithheld = true;
            record.replace(encoded);
            return false;
        });
    }
    if (carrier == Carrier::Mlb) return;
    std::pmr::vector<ByteView> views(&context.memory);
    views.reserve(records.size());
    for (const auto &record : records)
        views.emplace_back(record.bytes);
    std::pmr::vector<std::uint8_t> selected(records.size(), &context.memory);
    selectProjectionRecords(carrier, header, context.options.reader, views, selected, [&] { context.checkpoint(); });
    std::size_t index = 0;
    std::erase_if(records, [&](const TransformRecord &record) {
        const bool reachable = selected[index++];
        if (reachable || ((strict || keepHistory) && carrier == Carrier::Mzt
                && record.kind >= Occurrence && record.kind <= Binding))
            return false;
        ++context.report.omittedRecords;
        return true;
    });
}

void sortBindings(TransformRecords &records, TransformContext &context)
{
    const auto start = std::ranges::find(records, Binding, &TransformRecord::kind);
    const auto end = std::find_if(start, records.end(), [](const auto &entry) { return entry.kind != Binding; });
    if (std::distance(start, end) < 2)
        return;
    struct Key {
        std::size_t index;
        std::pmr::vector<std::uint8_t> tuple;
        Digest digest;
    };
    std::pmr::vector<Key> keys(&context.memory);
    keys.reserve(static_cast<std::size_t>(std::distance(start, end)));
    for (auto it = start; it != end; ++it) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(it->bytes, context);
        constexpr std::array<std::string_view, 3> fieldNames{"service", "account", "key"};
        std::array<Bytes, 3> encodedFields;
        std::size_t tupleSize = 1;
        for (std::size_t i = 0; i < fieldNames.size(); ++i) {
            const auto *field = member(body, fieldNames[i]);
            encodedFields[i] = field ? encodeRecord(*field) : Bytes{0xf6};
            tupleSize += encodedFields[i].size();
        }
        std::pmr::vector<std::uint8_t> tuple(&context.memory);
        tuple.reserve(tupleSize);
        tuple.push_back(0x83);
        for (const auto &bytes : encodedFields)
            tuple.insert(tuple.end(), bytes.begin(), bytes.end());
        keys.push_back({static_cast<std::size_t>(it - records.begin()), std::move(tuple), valueDigest(body)});
    }
    std::ranges::sort(keys, [](const Key &a, const Key &b) {
        return std::tie(a.tuple, a.digest, a.index) < std::tie(b.tuple, b.digest, b.index);
    });
    TransformRecords sorted(&context.memory);
    sorted.reserve(keys.size());
    for (const auto &key : keys)
        sorted.push_back(std::move(records[key.index]));
    const auto position = records.erase(start, end);
    records.insert(position, std::make_move_iterator(sorted.begin()), std::make_move_iterator(sorted.end()));
}

void historyHeader(Value &header, const TransformRecords &records, std::optional<SharePolicy> policy,
    bool incomplete, TransformContext &context)
{
    Names listeners(&context.memory), histories(&context.memory), ids(&context.memory), causalIds(&context.memory);
    for (const auto &record : records) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(record.bytes, context);
        addName(ids, textMember(body, "id"), context);
        if (kind == History || kind == Annotation)
            addName(listeners, textMember(body, "listener"), context);
        if (kind == History)
            addName(histories, textMember(body, "id"), context);
        if (kind == Link && textMember(body, "relation") == "same-listener") {
            addName(listeners, textMember(body, "from"), context);
            addName(listeners, textMember(body, "to"), context);
        }
        if (kind == Link || kind == Annotation)
            for (const auto field : {"supersedes", "cites"})
                for (const auto &id : items(member(body, field)))
                    addName(causalIds, asText(id), context);
    }
    if (policy) {
        const auto *source = member(header, "selection");
        Names selectedListeners(&context.memory), selectedHistories(&context.memory);
        for (const auto &id : listeners)
            if (containsName(member(source, "listeners"), id))
                addName(selectedListeners, id, context);
        for (const auto &id : histories)
            if (containsName(member(source, "histories"), id))
                addName(selectedHistories, id, context);
        setMember(header, "selection", historyScope(selectedListeners, selectedHistories));
    }
    setMember(header, "inventory", historyScope(listeners, histories));
    auto coverage = object();
    setMember(coverage, "current_state", stringValue(policy || incomplete ? "partial" : "complete"));
    setMember(coverage, "causal_history", stringValue(
        std::ranges::includes(ids, causalIds) ? "complete" : "partial"));
    setMember(header, "coverage", std::move(coverage));
    Value::Array omissions;
    for (std::string_view label : {"personal", "private", "unclassified"}) {
        if (policy && !policy->admits(label)) {
            auto entry = object();
            setMember(entry, "kind", stringValue("class-omitted"));
            setMember(entry, "class", stringValue(label));
            omissions.push_back(std::move(entry));
        }
    }
    if (incomplete) {
        auto entry = object();
        setMember(entry, "kind", stringValue("other"));
        omissions.push_back(std::move(entry));
    }
    if (!omissions.empty())
        setMember(header, "omissions", Value{std::move(omissions)});
    if (!policy)
        return;
    for (const auto &[field, category] : {std::pair{"previous", "personal"}, {"frontier", "private"}}) {
        if (auto *value = editMember(header, field); value && !marked(value)
            && !std::holds_alternative<std::monostate>(value->data))
            *value = withholding(category);
    }
}

void playlistHeader(Value &header, SharePolicy policy, TransformContext &context)
{
    context.report.historyOmitted = get<std::string>(member(header, "history")) != nullptr;
    if (!context.report.historyOmitted)
        return;
    eraseMember(header, "history");
    if (policy.unclassified) {
        if (!member(header, "losses"))
            setMember(header, "losses", Value{Value::Array{}});
        if (auto *losses = std::get_if<Value::Array>(&editMember(header, "losses")->data);
            losses && std::ranges::none_of(*losses, [](const Value &loss) { return asText(loss) == "history-omitted"; }))
            losses->push_back(stringValue("history-omitted"));
    }
}

}

Value historyScope(const ExportNames &listeners, const ExportNames &histories)
{
    const auto values = [](const ExportNames &names) {
        Value::Array result;
        result.reserve(names.size());
        for (const auto &name : names)
            result.push_back(stringValue(name));
        return Value{std::move(result)};
    };
    auto result = object();
    setMember(result, "listeners", values(listeners));
    setMember(result, "histories", values(histories));
    return result;
}

void selectPrivatePlaylist(const Value &header, TransformRecords &records, TransformContext &context)
{
    prune(records, header, Carrier::Mzt, context, true);
}

void describePrivateHistory(Value &header, TransformRecords &records, TransformContext &context)
{
    const auto before = records.size();
    prune(records, header, Carrier::Mhm, context, true);
    historyHeader(header, records, std::nullopt, records.size() != before, context);
}

void prunePrivateBundleExtensions(const Value &header, TransformRecords &records, TransformContext &context)
{
    const ProjectionClosure closure(Carrier::Mlb, header, records, context, true);
    std::size_t index = 0;
    std::erase_if(records, [&](const TransformRecord &record) {
        const auto keep = closure.keeps(index++);
        return record.kind == Ext && !keep;
    });
}

void projectSharingRecords(Carrier carrier, Value &header, TransformRecords &records, SharingOptions sharing,
    const ExportNames &knownDerived, TransformContext &context)
{
    auto derived = derivedIdentities(records, context);
    derived.insert(knownDerived.begin(), knownDerived.end());
    const SharePolicy policy{sharing.includePersonal, sharing.includeUnclassified};
    setMember(header, "profile", stringValue("sharing"));
    Value::Array included;
    if (policy.personal)
        included.push_back(stringValue("personal"));
    if (sharing.includePublic)
        included.push_back(stringValue("public"));
    if (policy.unclassified)
        included.push_back(stringValue("unclassified"));
    auto projection = object();
    setMember(projection, "included", Value{std::move(included)});
    setMember(header, "projection", std::move(projection));
    if (carrier == Carrier::Mzt)
        playlistHeader(header, policy, context);
    const auto beforeRedaction = valueDigest(header);
    requireRule(redactSharing(Header, header, carrier, context.options.reader.structure.profile, policy),
        "PRIV-SHARING-HEADER");
    if (carrier == Carrier::Mzt)
        context.report.playlistFieldsWithheld = beforeRedaction != valueDigest(header);

    admitRecords(records, header, carrier, policy, derived, context);
    prune(records, header, carrier, context);
    if (carrier == Carrier::Mhm) {
        const bool incomplete = std::ranges::any_of(items(member(header, "omissions")), [](const Value &entry) {
            return textMember(entry, "kind") == "other";
        });
        historyHeader(header, records, policy, incomplete, context);
    }
    sortExtensions(records, context);
}

void redactSharingExtract(Value &header, TransformRecords &records, TransformContext &context)
{
    const SharingRules rules(header, Carrier::Mzt);
    const auto policy = rules.sharePolicy();
    const auto profile = context.options.reader.structure.profile;
    if (!policy.personal)
        playlistHeader(header, policy, context);
    const auto beforeHeader = valueDigest(header);
    requireRule(redactSharing(Header, header, Carrier::Mzt, profile, policy), "PRIV-SHARING-HEADER");
    if (beforeHeader != valueDigest(header))
        context.report.playlistFieldsWithheld = true;
    const bool hasSources = get<Value::Array>(member(header, "sources")) != nullptr;

    std::erase_if(records, [&](TransformRecord &record) {
        context.checkpoint();
        auto [kind, body] = decodeNamed(record.bytes, context);
        const auto omit = [&] {
            ++context.report.omittedRecords;
            return true;
        };
        if (!policy.personal && kind >= Former && kind <= Binding)
            return omit();
        if (!redactSharing(kind, body, Carrier::Mzt, profile, policy)) {
            requireRule(kind != Occurrence && (kind < Former || kind > Binding), "PRIV-SHARING-ORDER");
            return omit();
        }
        if (!hasSources) {
            if (kind == Occurrence || kind == Former) {
                if (auto *source = editMember(body, "source"); get<Value::Map>(source))
                    eraseMember(*source, "source");
            } else if (kind == Version) {
                if (!items(member(body, "sources")).empty())
                    eraseMember(body, "sources");
            }
        }
        auto encoded = encodeNamed(kind, body);
        if (kind == Occurrence && !std::ranges::equal(encoded, record.bytes))
            context.report.playlistFieldsWithheld = true;
        record.replace(encoded);
        return false;
    });

    prune(records, header, Carrier::Mzt, context, false, policy.personal);
    if (policy.personal)
        sortBindings(records, context);
    sortExtensions(records, context);
}

TransformReport projectSharingDocument(const std::filesystem::path &input, const std::filesystem::path &destination,
    SharingOptions sharing, const TransformOptions &options)
try {
    TransformContext context(options);
    CapturedDocument document(context);
    const auto source = TransformInput(context).read(input, {}, &document);
    requireRule(source.carrier != Carrier::Mlb, "SHARE-EXTRACT-FIRST");
    auto [kind, header] = decodeNamed(document.header, context);
    projectSharingRecords(source.carrier, header, document.shared, sharing, ExportNames(&context.memory), context);
    writeCheckedDocument(source.carrier, header, document.shared, destination, context, true);
    return context.result();
} catch (const std::bad_alloc &) {
    throw CodecError("RESOURCE-REFUSED");
} catch (const std::system_error &) {
    throw CodecError("TRANSFORM-IO");
}

}
