#include "DocumentReadInternal.h"

#include "ClaimGraph.h"
#include "PlaylistHistory.h"
#include "RecordReferences.h"

#include <algorithm>
#include <bit>
#include <fstream>
#include <map>
#include <ranges>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace muzaiten::musicdata {
namespace {

using namespace std::string_view_literals;
using enum RecordKind;
using NodeList = std::pmr::vector<NodeId>;

constexpr std::size_t offset(RecordKind kind) { return static_cast<std::size_t>(kind); }

bool imageKind(std::string_view kind) { return oneOf(kind, "catalogue-image/1|private-image/1"); }
bool audioKind(std::string_view kind) { return oneOf(kind, "chromaprint/1|audio-match/1"); }
bool metadataKind(std::string_view kind) { return oneOf(kind, "catalogue-metadata/1|private-metadata/1"); }

enum class Tier : std::uint8_t { None, Support, Context, Selected };

struct Node {
    std::string_view name;
    std::string_view kind;
    std::size_t segment = 0;
    NodeId component;
    unsigned rank = 0;
};

struct Reference {
    NodeId target;
    bool alias;
};

struct Edge {
    NodeId from, to;
    Tier threshold, tier;
};

struct CausalConstraint {
    NodeId target;
    std::string_view kinds;
};

struct Assertion {
    NodeId node;
    Digest key;
    std::size_t parentsStart, parentsEnd;
};

struct Edit {
    NodeId edit, node;
    Digest key, provenance;
    std::optional<Digest> value;
};

struct Image {
    NodeId subject;
    std::optional<std::array<std::uint8_t, 33>> pdq;
    std::optional<std::uint64_t> width;
    std::optional<std::uint64_t> height;
};

struct Similar {
    NodeId from, to;
    NodeId first, second;
    bool accepted;
};

struct ImmutableField {
    Digest path;
    std::optional<Digest> value;
    std::optional<std::pmr::vector<ImmutableField>> nested;
};

void joinImmutableFields(std::pmr::vector<ImmutableField> &heldFields, std::pmr::vector<ImmutableField> &incomingFields)
{
    requireRule(heldFields.size() == incomingFields.size(), "ID-DUP");
    for (std::size_t i = 0; i < incomingFields.size(); ++i) {
        auto &held = heldFields[i];
        auto &incoming = incomingFields[i];
        requireRule(held.path == incoming.path, "ID-DUP");
        const bool heldWithheld = !held.value && !held.nested;
        const bool incomingWithheld = !incoming.value && !incoming.nested;
        if (heldWithheld) {
            held.value = incoming.value;
            held.nested = std::move(incoming.nested);
        } else if (incomingWithheld) {
            continue;
        } else if (held.nested && incoming.nested) {
            joinImmutableFields(*held.nested, *incoming.nested);
        } else {
            requireRule(held.value && incoming.value && held.value == incoming.value, "ID-DUP");
        }
    }
}

struct ListenWitness {
    NodeId history;
    std::string_view witness;
};

struct MemberSubject {
    NodeId collection;
    std::string_view kind;
};

struct CollectionReading {
    NodeId collection, member;
};

struct Inventory {
    explicit Inventory(std::pmr::memory_resource *memory)
        : listeners(memory), histories(memory), playlists(memory), collections(memory) {}

    void read(const Value &body, const auto &intern)
    {
        readList(listeners, items(member(body, "listeners")), intern);
        readList(histories, items(member(body, "histories")), intern);
        readList(playlists, items(member(body, "playlists")), intern);
        readList(collections, items(member(body, "collections")), intern);
    }

    bool matches(const Inventory &other) const
    {
        return listeners == other.listeners && histories == other.histories
            && playlists == other.playlists && collections == other.collections;
    }

    std::pmr::set<NodeId> listeners, histories, playlists, collections;

private:
    static void readList(std::pmr::set<NodeId> &dest, const Value::Array &array, const auto &intern)
    {
        for (const auto &value : array)
            dest.insert(intern(asText(value)));
    }
};

Digest assertionKey(RecordKind kind, const Value &body)
{
    if (kind == Link)
        return linkKey(body);
    Sha256 hash;
    hash.addText(recordName(kind));
    for (const auto field : {"listener", "subject", "kind"})
        hash.addText(textMember(body, field));
    return hash.finish();
}

bool historyControl(RecordKind kind)
{
    return kind >= Version && kind <= Binding;
}

unsigned admittedSubject(std::string_view kind)
{
    if (kind == "artist")
        return 1;
    if (kind == "recording")
        return 2;
    if (kind == "release")
        return 4;
    return 0;
}

std::string_view witnessName(std::string_view name)
{
    for (const auto word : {"native-player"sv, "manual"sv, "provider-row"sv, "receipt"sv, "bridge"sv,
                           "native"sv, "imported"sv, "received"sv})
        if (word == name)
            return word;
    throw CodecError("LISTEN-WITNESS");
}

class StrictRead;

// Segment-local indexes are released before the next stream starts. The chain
// keeps only facts needed to resolve descendants and check immutable copies.
class Segment final : public RecordVisitor {
public:
    Segment(StrictRead &chain, const ReaderOptions &options, bool bundled);
    void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) override;
    void finish(const Digest &trailerDigest) override;
    void startProjection(Carrier format, const Value &header);
    NodeId addProjectionRecord(RecordKind kind, const Value &body);
    std::pmr::vector<Tier> historyTiers();

private:
    void start(Carrier carrier, const Value &header);
    void startSection(const Value &header);
    void add(RecordKind kind, const Value &body, ByteView raw);
    void sort(RecordKind kind, const Value &body, NodeId node, ByteView raw);
    void addReferences(RecordKind kind, const Value &body, NodeId node);
    void addRelease(const Value &body, NodeId node);
    void addListen(const Value &body, NodeId node);
    void addEvidence(const Value &body, NodeId node);
    void addLink(const Value &body, NodeId node);
    void addAnnotation(const Value &body, NodeId node);
    void addExtension(const Value &body, NodeId node);
    void assertion(RecordKind kind, const Value &body, NodeId node);
    void ref(NodeId from, NodeId to, bool alias = false);
    void edge(NodeId from, NodeId to, Tier threshold, Tier tier);
    void checkReferences() const;
    void checkSimilar() const;
    void checkCollections() const;
    void checkCausal() const;

    StrictRead &chain;
    const ReaderOptions &options;
    bool bundled;
    std::pmr::memory_resource *memory;
    Carrier carrier{};
    std::optional<SharingRules> sharing;
    std::optional<PlaylistHistory> playlist;
    NodeId playlistNode = noNode;
    NodeId currentOwner = noNode;
    NodeId generation = noNode;
    bool sectionRetired = false;
    bool causalComplete = false;
    bool subjectlessExtension = false;
    Inventory expected, observed, selection;
    std::array<std::string_view, offset(Count)> lastSorted{};
    std::pmr::string lastExtKind;
    std::pmr::vector<std::uint8_t> lastExt;
    std::pmr::vector<Reference> refs;
    std::pmr::vector<std::pair<NodeId, NodeId>> retiredFormers;
    std::pmr::vector<std::pair<NodeId, NodeId>> segmentRefs;
    std::pmr::vector<std::pair<NodeId, NodeId>> aliases;
    std::pmr::vector<Edge> edges;
    std::pmr::vector<CausalConstraint> causal;
    std::pmr::map<Digest, NodeId> linkKeys;
    NodeList seeds, contextSeeds, carried;
    std::pmr::set<NodeId> selectedSources;
    std::pmr::vector<Similar> similar;
    std::pmr::vector<ListenWitness> witnesses;
    std::pmr::vector<MemberSubject> subjects;
    std::pmr::vector<CollectionReading> readings;
    std::pmr::set<std::pmr::string, std::less<>> configs;
};

class StrictRead final : public HistoryLinks {
public:
    explicit StrictRead(const ReaderOptions &options)
        : cancelled(options.cancelled), memory(options.retainedBudget), names(&memory), nodes(&memory), meanings(&memory), immutable(&memory),
          repeated(&memory),
          histories(&memory), images(&memory), admits(&memory), memberCollection(&memory),
          pendingCausal(&memory), generations(&memory), assertions(&memory), assertionByNode(&memory),
          assertionParents(&memory), edits(&memory), editByNode(&memory) {}

    void checkpoint() const { requireRule(!cancelled || !cancelled(), "CANCELLED"); }

    NodeId intern(std::string_view name)
    {
        checkpoint();
        const auto it = names.find(name);
        if (it != names.end())
            return it->second;
        const auto number = nodes.size();
        const auto [entry, inserted] = names.emplace(std::pmr::string(name, &memory), number);
        nodes.push_back({entry->first, {}, 0, number});
        return number;
    }

    NodeId anonymous()
    {
        const auto number = nodes.size();
        nodes.push_back({{}, "ext", segment, number});
        return number;
    }

    NodeId identify(std::string_view name, std::string_view kind) override
    {
        const auto id = intern(name);
        auto &node = nodes[id];
        requireRule(node.segment != segment && (node.kind.empty() || node.kind == kind), "ID-DUP");
        node.kind = kind;
        node.segment = segment;
        if (const auto pending = pendingCausal.find(id); pending != pendingCausal.end()) {
            requireRule(oneOf(kind, pending->second), "ID-KIND");
            pendingCausal.erase(pending);
        }
        return id;
    }

    std::string_view identity(NodeId node) const override { return nodes[node].name; }
    bool held(NodeId node) const { return !nodes[node].kind.empty(); }

    NodeId root(NodeId node)
    {
        while (nodes[node].component != node) {
            nodes[node].component = nodes[nodes[node].component].component;
            node = nodes[node].component;
        }
        return node;
    }

    void connect(NodeId one, NodeId other) override
    {
        if (!playlistCarrier)
            return;
        one = root(one);
        other = root(other);
        if (one == other)
            return;
        if (nodes[one].rank < nodes[other].rank)
            std::swap(one, other);
        nodes[other].component = one;
        if (nodes[one].rank == nodes[other].rank)
            ++nodes[one].rank;
    }

    void meaning(NodeId node, const Digest &digest) override
    {
        if (observer)
            observer->historyMeaning(identity(node), digest);
        if (playlistCarrier)
            return;
        const auto [it, inserted] = meanings.try_emplace(node, digest);
        requireRule(inserted || it->second == digest, "HISTORY-IDENTITY");
    }

    RecordVisitor *observer = nullptr;
    const std::function<bool()> &cancelled;
    void remember(RecordKind kind, const Value &body, NodeId node);
    void expectCausal(const CausalConstraint &constraint);
    std::vector<ClaimDiagnostic> diagnostics();
    // Hashes of the identities that documents after the first one hold. A shared
    // hash keeps a record too many, never one too few.
    void repeats(std::string_view id) { repeated.insert(std::hash<std::string_view>{}(id)); }

    RetainedBudget memory;
    std::pmr::map<std::pmr::string, NodeId, std::less<>> names;
    std::pmr::vector<Node> nodes;
    std::pmr::unordered_map<NodeId, Digest> meanings;
    std::pmr::unordered_map<NodeId, std::pmr::vector<ImmutableField>> immutable;
    std::pmr::unordered_set<std::size_t> repeated;
    bool repeatsKnown = false;
    std::pmr::unordered_map<NodeId, std::string_view> histories;
    std::pmr::unordered_map<NodeId, Image> images;
    std::pmr::unordered_map<NodeId, unsigned> admits;
    std::pmr::unordered_map<NodeId, NodeId> memberCollection;
    std::pmr::unordered_map<NodeId, std::string_view> pendingCausal;
    std::pmr::set<NodeId> generations;
    std::pmr::vector<Assertion> assertions;
    std::pmr::unordered_map<NodeId, std::size_t> assertionByNode;
    NodeList assertionParents;
    std::pmr::vector<Edit> edits;
    std::pmr::unordered_map<NodeId, std::size_t> editByNode;
    std::optional<BundleRecoveryPoint> last;
    std::size_t segment = 1;
    bool newest = false;
    bool profileSharing = false;
    bool playlistCarrier = false;
};

void StrictRead::remember(RecordKind kind, const Value &body, NodeId node)
{
    if (node == noNode || (kind != Mark && kind != History && kind != Listen && kind != Annotation
        && kind != Link && kind != Evidence && kind != Ext))
        return;
    // An identity occurs once per document, so only a later document of the chain reads what this one adds.
    if (newest && !immutable.contains(node))
        return;
    if (repeatsKnown && !repeated.contains(std::hash<std::string_view>{}(identity(node)))) {
        requireRule(segment == 1, "MLB-CHAIN");
        return;
    }
    const auto record = recordName(kind);
    auto fields = std::pmr::vector<ImmutableField>(&memory);
    const auto makeField = [&](std::string_view name, std::string_view nestedName, const Value &value) {
        Sha256 key;
        key.addText(name);
        key.addText(nestedName);
        std::string path(name);
        if (!nestedName.empty()) {
            path += '.';
            path += nestedName;
        }
        const auto digest = markableMember(record, path) && isWithheld(value)
            ? std::nullopt : std::optional(valueDigest(value));
        return ImmutableField{key.finish(), digest, std::nullopt};
    };
    for (const auto &[key, value] : std::get<Value::Map>(body.data)) {
        const auto field = asText(key);
        if ((field == "attribution" || (kind == Mark && field == "span")) && get<Value::Map>(&value)) {
            Sha256 keyHash;
            keyHash.addText(field);
            keyHash.addText({});
            auto children = std::pmr::vector<ImmutableField>(&memory);
            for (const auto &[name, child] : std::get<Value::Map>(value.data))
                children.push_back(makeField(field, asText(name), child));
            fields.push_back({keyHash.finish(), std::nullopt, std::move(children)});
        } else {
            fields.push_back(makeField(field, {}, value));
        }
    }
    const auto [it, inserted] = immutable.try_emplace(node, std::move(fields));
    if (!inserted)
        joinImmutableFields(it->second, fields);
}

void StrictRead::expectCausal(const CausalConstraint &constraint)
{
    const auto [target, allowed] = constraint;
    if (held(target)) {
        requireRule(oneOf(nodes[target].kind, allowed), "ID-KIND");
    } else {
        // A specific parent kind is tighter than the three citation kinds.
        const auto [it, inserted] = pendingCausal.try_emplace(target, allowed);
        if (!inserted && it->second != allowed && !allowed.contains('|')) {
            requireRule(oneOf(allowed, it->second), "ID-KIND");
            it->second = allowed;
        }
    }
}

Segment::Segment(StrictRead &store, const ReaderOptions &settings, bool requireBundle)
    : chain(store), options(settings), bundled(requireBundle), memory(&store.memory),
      expected(memory), observed(memory), selection(memory), lastExtKind(memory), lastExt(memory),
      refs(memory), retiredFormers(memory), segmentRefs(memory), aliases(memory), edges(memory), causal(memory),
      linkKeys(memory), seeds(memory), contextSeeds(memory), carried(memory),
      selectedSources(memory), similar(memory), witnesses(memory),
      subjects(memory), readings(memory), configs(memory) {}

void Segment::start(Carrier format, const Value &header)
{
    carrier = format;
    requireRule(!bundled || carrier == Carrier::Mlb, "MLB-CHAIN");
    chain.playlistCarrier = carrier == Carrier::Mzt;
    sharing.emplace(header, carrier);
    sharing->check(Header, header, options.structure.profile);
    if (carrier == Carrier::Mzt) {
        startSection(header);
        return;
    }
    causalComplete = text(member(member(header, "coverage"), "causal_history")) == "complete";
    const auto intern = [&](std::string_view id) { return chain.intern(id); };
    expected.read(*member(header, "inventory"), intern);
    if (carrier == Carrier::Mhm) {
        selection.read(*member(header, "selection"), intern);
        if (sharing->enabled()) {
            requireRule(std::ranges::includes(expected.histories, selection.histories)
                && std::ranges::includes(expected.listeners, selection.listeners), "MHM-SELECTION");
        }
        return;
    }
    const auto *base = member(header, "base");
    requireRule(bool(base) == chain.last.has_value(), "MLB-CHAIN");
    if (base) {
        requireRule(chain.last->generation == textMember(*base, "generation")
            && std::ranges::equal(chain.last->digest, *get<Bytes>(member(*base, "sha256")))
            && sharing->enabled() == chain.profileSharing, "MLB-CHAIN");
    }
    generation = chain.intern(textMember(header, "generation"));
    requireRule(chain.generations.insert(generation).second, "MLB-CHAIN");
}

void Segment::startSection(const Value &header)
{
    if (playlist) {
        playlist->finish();
        playlist.reset();
    }
    playlistNode = chain.identify(textMember(header, "playlist"), "playlist");
    const auto *flag = get<bool>(member(header, "retired"));
    sectionRetired = carrier == Carrier::Mlb && flag && *flag;
    if (carrier == Carrier::Mlb)
        observed.playlists.insert(playlistNode);
    playlist.emplace(header, playlistNode, chain, memory,
        carrier == Carrier::Mzt ? options.currentRevision : std::nullopt);
}

void Segment::record(Carrier format, RecordKind kind, const Value &body, ByteView raw)
{
    chain.checkpoint();
    if (kind == Header) {
        start(format, body);
        return;
    }
    checkSemanticRecord(kind, body);
    sharing->check(kind, body, options.structure.profile);
    if (kind == Section) {
        startSection(body);
        return;
    }
    if (playlist)
        playlist->addBytes(raw);
    add(kind, body, raw);
}

void Segment::startProjection(Carrier format, const Value &header)
{
    carrier = format;
    chain.playlistCarrier = format == Carrier::Mzt;
    if (format == Carrier::Mzt)
        playlistNode = chain.identify(textMember(header, "playlist"), "playlist");
    else
        selection.read(*member(header, "selection"), [&](std::string_view id) { return chain.intern(id); });
}

NodeId Segment::addProjectionRecord(RecordKind kind, const Value &body)
{
    const auto id = textMember(body, "id");
    const auto node = id.empty() ? chain.anonymous() : chain.identify(id, kind == Former ? "occurrence"sv : recordName(kind));
    if (kind == Occurrence || kind == Former || kind == Revision || kind == Version || kind == Proposal)
        chain.connect(playlistNode, node);
    if (kind == Trace) {
        for (const auto &episode : items(member(body, "episodes")))
            chain.connect(playlistNode, chain.identify(textMember(episode, "id"), "episode"));
    }
    addReferences(kind, body, node);
    return node;
}

void Segment::sort(RecordKind kind, const Value &body, NodeId node, ByteView raw)
{
    if (kind == Ext) {
        const auto extKind = textMember(body, "kind");
        requireRule(lastExtKind < extKind || (lastExtKind == extKind
            && std::ranges::lexicographical_compare(lastExt, raw)), "REC-SORT");
        lastExtKind = extKind;
        lastExt.assign(raw.begin(), raw.end());
    } else if (node != noNode && kind != Occurrence && kind != Former && !historyControl(kind)) {
        auto &last = lastSorted[offset(kind)];
        requireRule(last < chain.identity(node), "REC-SORT");
        last = chain.identity(node);
    }
}

void Segment::add(RecordKind kind, const Value &body, ByteView raw)
{
    const auto spelling = textMember(body, "id");
    NodeId node = noNode;
    if (!spelling.empty())
        node = chain.identify(spelling, kind == Former ? "occurrence"sv : recordName(kind));
    else if (kind == Ext && carrier != Carrier::Mlb)
        node = chain.anonymous();
    sort(kind, body, node, raw);
    if (carrier != Carrier::Mlb && node != noNode)
        carried.push_back(node);
    if (carrier == Carrier::Mlb) {
        currentOwner = (kind >= Occurrence && kind <= Binding) ? playlistNode : noNode;
        chain.remember(kind, body, node);
        if (sectionRetired && kind == Former && node != noNode)
            retiredFormers.emplace_back(playlistNode, node);
    }
    if (kind == Occurrence || kind == Former)
        playlist->addPlace(kind, body, node);
    if (historyControl(kind))
        playlist->addControl(kind, body, node);
    addReferences(kind, body, node);
}

void Segment::edge(NodeId from, NodeId to, Tier threshold, Tier tier)
{
    if (carrier == Carrier::Mhm && from != noNode && to != noNode)
        edges.push_back({from, to, threshold, tier});
}

void Segment::ref(NodeId from, NodeId to, bool alias)
{
    refs.push_back({to, alias});
    if (carrier == Carrier::Mlb)
        segmentRefs.emplace_back(to, currentOwner);
    if (carrier == Carrier::Mzt)
        chain.connect(from, to);
    if (!alias)
        edge(from, to, Tier::Support, Tier::Support);
}

void Segment::addRelease(const Value &body, NodeId node)
{
    for (const auto &medium : items(member(body, "media"))) {
        for (const auto &track : items(member(medium, "tracks"))) {
            const auto trackNode = chain.identify(textMember(track, "id"), "track");
            if (carrier != Carrier::Mlb)
                carried.push_back(trackNode);
            chain.connect(node, trackNode);
            edge(trackNode, node, Tier::Support, Tier::Support);
            edge(trackNode, node, Tier::Context, Tier::Context);
            for (const auto &credit : items(member(track, "credits"))) {
                const auto artist = chain.intern(textMember(credit, "artist"));
                edge(node, artist, Tier::Context, Tier::Context);
            }
        }
    }
}

void Segment::addListen(const Value &body, NodeId node)
{
    const auto history = chain.intern(textMember(body, "history"));
    witnesses.push_back({history, witnessName(textMember(body, "witness"))});
    if (carrier == Carrier::Mhm && selection.histories.contains(history))
        seeds.push_back(node);
    if (const auto *recording = get<std::string>(member(body, "recording"))) {
        const auto target = chain.intern(*recording);
        edge(node, target, Tier::Selected, Tier::Context);
    }
    const auto *source = member(body, "source");
    if (carrier == Carrier::Mhm && selection.histories.contains(history)) {
        for (const auto field : {"file", "listing"}) {
            if (const auto *spelling = get<std::string>(member(source, field))) {
                // This source seeds its audio observations, not other context dependents.
                selectedSources.insert(chain.intern(*spelling));
            }
        }
    }
}

void Segment::addEvidence(const Value &body, NodeId node)
{
    const auto subject = chain.intern(textMember(body, "subject"));
    const auto kind = textMember(body, "kind");
    const auto *value = member(body, "value");
    edge(subject, node, Tier::Selected, Tier::Selected);
    if (catalogueEntity(prefix(chain.identity(subject))) && (kind == "claim/1" || metadataKind(kind) || audioKind(kind)))
        edge(subject, node, Tier::Context, Tier::Context);
    if (audioKind(kind) && selectedSources.contains(subject))
        contextSeeds.push_back(node);
    if (imageKind(kind)) {
        auto &image = chain.images.try_emplace(node, Image{subject, std::nullopt, std::nullopt, std::nullopt}).first->second;
        if (const auto *pdq = get<Bytes>(member(member(value, "signatures"), "pdq/2")); pdq && pdq->size() == 33)
            std::ranges::copy(*pdq, image.pdq.emplace().begin());
        if (const auto *w = get<std::uint64_t>(member(value, "width")))
            image.width = *w;
        if (const auto *h = get<std::uint64_t>(member(value, "height")))
            image.height = *h;
    }
    if (carrier == Carrier::Mlb && kind == "collection-reading/1") {
        for (const auto &item : items(member(value, "members"))) {
            const auto target = chain.intern(asText(item));
            readings.push_back({subject, target});
        }
    }
}

void Segment::assertion(RecordKind kind, const Value &body, NodeId node)
{
    const auto key = assertionKey(kind, body);
    const auto [entry, fresh] = chain.assertionByNode.try_emplace(node, chain.assertions.size());
    const auto start = chain.assertionParents.size();
    for (const auto &parent : items(member(body, "supersedes"))) {
        const auto target = chain.intern(asText(parent));
        if (fresh)
            chain.assertionParents.push_back(target);
        causal.push_back({target, recordName(kind)});
        if (carrier == Carrier::Mlb)
            segmentRefs.emplace_back(target, currentOwner);
    }
    if (fresh)
        chain.assertions.push_back({node, key, start, chain.assertionParents.size()});
    for (const auto &cite : items(member(body, "cites"))) {
        const auto spelling = asText(cite);
        const auto target = chain.intern(spelling);
        causal.push_back({target, "link|evidence|annotation"});
        if (carrier == Carrier::Mlb)
            segmentRefs.emplace_back(target, currentOwner);
        if (oneOf(prefix(spelling), "link|evidence"))
            edge(node, target, Tier::Support, Tier::Support);
    }
    if (kind == Link && carrier == Carrier::Mhm) {
        const auto [it, inserted] = linkKeys.try_emplace(key, node);
        if (!inserted) {
            edge(node, it->second, Tier::Support, Tier::Support);
            edge(it->second, node, Tier::Support, Tier::Support);
        }
    }
    if (const auto *edit = get<std::string>(member(body, "edit"))) {
        Sha256 provenance;
        for (const auto field : {"origin", "at", "kind", "state"})
            provenance.add(valueDigest(*member(body, field)));
        const auto *value = member(body, "value");
        const auto digest = value && !marked(value) ? std::optional(valueDigest(*value)) : std::nullopt;
        const auto [editEntry, freshEdit] = chain.editByNode.try_emplace(node, chain.edits.size());
        if (freshEdit) {
            chain.edits.push_back({chain.intern(*edit), node, key, provenance.finish(), digest});
        } else if (!chain.edits[editEntry->second].value && digest) {
            chain.edits[editEntry->second].value = digest;
        }
    }
}

void Segment::addLink(const Value &body, NodeId node)
{
    assertion(Link, body, node);
    const auto relation = textMember(body, "relation");
    const auto from = chain.intern(textMember(body, "from"));
    const auto target = referenceRelation(relation) ? chain.intern(textMember(body, "to")) : noNode;
    const bool alias = aliasRelation(relation);
    if (alias && carrier == Carrier::Mzt)
        aliases.emplace_back(from, target);
    if (!alias)
        edge(from, node, Tier::Selected, Tier::Selected);
    if (relation == "same-listener") {
        observed.listeners.insert(from);
        observed.listeners.insert(target);
        if (carrier == Carrier::Mhm && (selection.listeners.contains(from) || selection.listeners.contains(target)))
            seeds.push_back(node);
    } else if (relation == "same-listen") {
        edge(from, node, Tier::Selected, Tier::Selected);
        edge(target, node, Tier::Selected, Tier::Selected);
    } else if (relation == "same-as") {
        if (catalogueEntity(prefix(chain.identity(from)))) {
            edge(from, node, Tier::Context, Tier::Context);
            edge(target, node, Tier::Context, Tier::Context);
        }
    } else if (relation == "identified-by") {
        edge(from, node, Tier::Context, Tier::Context);
    } else if (relation == "listen-of") {
        edge(node, target, Tier::Selected, Tier::Context);
    } else if (relation == "similar-cover") {
        const auto &cites = items(member(body, "cites"));
        similar.push_back({from, target, chain.intern(asText(cites[0])), chain.intern(asText(cites[1])),
            textMember(body, "state") == "accepted"});
    }
}

void Segment::addAnnotation(const Value &body, NodeId node)
{
    assertion(Annotation, body, node);
    const auto listener = chain.intern(textMember(body, "listener"));
    const auto subject = chain.intern(textMember(body, "subject"));
    observed.listeners.insert(listener);
    if (carrier == Carrier::Mhm && selection.listeners.contains(listener))
        seeds.push_back(node);
    const auto subjectKind = prefix(chain.identity(subject));
    if (subjectKind == "mark")
        edge(node, subject, Tier::Selected, Tier::Selected);
    else if (catalogueEntity(subjectKind))
        edge(node, subject, Tier::Selected, Tier::Context);
}

void Segment::addExtension(const Value &body, NodeId node)
{
    const auto &about = items(member(body, "about"));
    if (carrier == Carrier::Mlb && about.empty()) {
        const auto name = textMember(body, "kind");
        requireRule(configs.emplace(name).second, "MLB-CONFIG");
    }
    if (carrier == Carrier::Mhm && about.empty())
        subjectlessExtension = true;
    for (const auto &value : about) {
        const auto target = chain.intern(asText(value));
        edge(target, node, Tier::Context, Tier::Selected);
    }
}

void Segment::addReferences(RecordKind kind, const Value &body, NodeId node)
{
    recordReferences(carrier, kind, body, [&](std::string_view target, ReferenceSlot slot) {
        ref(node, chain.intern(target), slot == ReferenceSlot::Alias);
    });
    switch (kind) {
    case Release: addRelease(body, node); break;
    case Mark: {
        const auto subject = chain.intern(textMember(body, "subject"));
        if (catalogueEntity(prefix(chain.identity(subject))))
            edge(node, subject, Tier::Selected, Tier::Context);
        break;
    }
    case Listen: addListen(body, node); break;
    case Evidence: addEvidence(body, node); break;
    case Link: addLink(body, node); break;
    case Annotation: addAnnotation(body, node); break;
    case Ext: addExtension(body, node); break;
    case History:
        chain.histories.insert_or_assign(node, witnessName(textMember(body, "kind")));
        observed.histories.insert(node);
        observed.listeners.insert(chain.intern(textMember(body, "listener")));
        if (carrier == Carrier::Mhm && selection.histories.contains(node))
            seeds.push_back(node);
        break;
    case Collection: {
        unsigned admits = 0;
        for (const auto &subject : items(member(body, "admits")))
            admits |= admittedSubject(asText(subject));
        chain.admits.insert_or_assign(node, admits);
        observed.collections.insert(node);
        break;
    }
    case Member: {
        const auto collection = chain.intern(textMember(body, "collection"));
        chain.memberCollection.insert_or_assign(node, collection);
        if (const auto *subject = get<std::string>(member(body, "subject"))) {
            const auto name = prefix(*subject);
            const auto kindSpelling = name == "artist" ? "artist"sv : name == "release" ? "release"sv : "recording"sv;
            subjects.push_back({collection, kindSpelling});
        }
        break;
    }
    default: break;
    }
}

void Segment::checkReferences() const
{
    for (const auto [target, alias] : refs) {
        const auto &node = chain.nodes[target];
        const auto expectedKind = prefix(node.name);
        if (chain.held(target)) {
            requireRule(node.kind == expectedKind, carrier == Carrier::Mlb ? "MLB-CLOSURE" : "ID-KIND");
        } else if (!alias) {
            if (carrier == Carrier::Mzt)
                throw CodecError("ID-REF-UNRESOLVED");
            if (carrier == Carrier::Mhm)
                requireRule(!historyRecordKind(expectedKind), "MHM-CLOSURE");
            else
                requireRule(oneOf(expectedKind, "listener|origin|run|edit"), "MLB-CLOSURE");
        }
    }
    for (const auto &[a, b] : aliases)
        requireRule(chain.held(a) || chain.held(b), "ID-REF-UNRESOLVED");
    for (const auto &[history, witness] : witnesses) {
        const auto it = chain.histories.find(history);
        requireRule(it != chain.histories.end() && witnessMatches(it->second, witness), "LISTEN-WITNESS");
    }
}

void Segment::checkCausal() const
{
    for (const auto &constraint : causal) {
        if (causalComplete)
            requireRule(chain.held(constraint.target),
                carrier == Carrier::Mhm ? "MHM-CAUSAL-COMPLETE" : "MLB-CAUSAL-COMPLETE");
        if (carrier == Carrier::Mlb) {
            chain.expectCausal(constraint);
        } else if (chain.held(constraint.target)) {
            requireRule(oneOf(chain.nodes[constraint.target].kind, constraint.kinds), "ID-KIND");
        }
    }
}

void Segment::checkCollections() const
{
    for (const auto &[collection, subject] : subjects) {
        const auto it = chain.admits.find(collection);
        requireRule(it != chain.admits.end() && (it->second & admittedSubject(subject)), "COLLECTION-ADMITS");
    }
    for (const auto &[collection, memberId] : readings) {
        const auto it = chain.memberCollection.find(memberId);
        requireRule(it != chain.memberCollection.end() && it->second == collection, "COLLECTION-READING");
    }
}

void Segment::checkSimilar() const
{
    constexpr auto rule = "ARTWORK-SIMILAR";
    for (const auto &link : similar) {
        const auto a = chain.images.find(link.first);
        const auto b = chain.images.find(link.second);
        requireRule(a != chain.images.end() && b != chain.images.end(), rule);
        const auto &left = a->second;
        const auto &right = b->second;
        requireRule((left.subject == link.from && right.subject == link.to)
            || (left.subject == link.to && right.subject == link.from), rule);
        if (!link.accepted)
            continue;
        const auto coverShaped = [](const Image &image) {
            if (!image.width || !image.height || *image.width == 0 || *image.height == 0)
                return false;
            const auto [shorter, longer] = std::minmax(*image.width, *image.height);
            return shorter >= 100 && longer <= shorter + shorter / 4;
        };
        const auto balanced = [](const std::array<std::uint8_t, 33> &pdq) {
            int ones = 0;
            for (std::size_t i = 0; i < 32; ++i)
                ones += std::popcount(static_cast<unsigned>(pdq[i]));
            return ones >= 16 && ones <= 240;
        };
        requireRule(left.pdq && right.pdq && left.pdq->back() >= 50 && right.pdq->back() >= 50
            && balanced(*left.pdq) && balanced(*right.pdq)
            && coverShaped(left) && coverShaped(right), rule);
        int distance = 0;
        for (std::size_t i = 0; i < 32; ++i)
            distance += std::popcount(static_cast<unsigned>((*left.pdq)[i] ^ (*right.pdq)[i]));
        requireRule(distance <= 29, rule);
    }
}

std::pmr::vector<Tier> Segment::historyTiers()
{
    std::ranges::sort(edges, {}, &Edge::from);
    const auto outgoing = [&](NodeId node) {
        return std::ranges::equal_range(edges, node, {}, &Edge::from);
    };
    std::pmr::vector<Tier> tiers(chain.nodes.size(), Tier::None, memory);
    NodeList work(memory);
    const auto promote = [&](NodeId node, Tier tier) {
        if (chain.held(node) && tier > tiers[node]) {
            tiers[node] = tier;
            work.push_back(node);
        }
    };
    for (const auto node : seeds)
        promote(node, Tier::Selected);
    for (const auto node : contextSeeds)
        promote(node, Tier::Context);
    while (!work.empty()) {
        chain.checkpoint();
        const auto node = work.back();
        work.pop_back();
        for (const auto &entry : outgoing(node)) {
            if (tiers[node] >= entry.threshold)
                promote(entry.to, entry.tier);
        }
    }
    return tiers;
}

void Segment::finish(const Digest &digest)
{
    chain.checkpoint();
    if (playlist)
        playlist->finish();
    checkReferences();
    if (carrier == Carrier::Mzt) {
        const auto root = chain.root(playlistNode);
        for (const auto node : carried)
            requireRule(chain.root(node) == root
                || oneOf(chain.nodes[node].kind, "revision|version|proposal"), "CLOSURE-UNREACHABLE");
    } else {
        requireRule(expected.matches(observed), carrier == Carrier::Mhm ? "MHM-INVENTORY" : "MLB-INVENTORY");
        if (carrier == Carrier::Mhm) {
            const auto tiers = historyTiers();
            for (const auto node : carried)
                requireRule(chain.nodes[node].kind == "track" || tiers[node] != Tier::None, "MHM-TIERS");
            requireRule(!subjectlessExtension, "EXT-SUBJECTLESS");
        }
    }
    checkCausal();
    checkSimilar();
    if (carrier == Carrier::Mlb) {
        if (!retiredFormers.empty()) {
            std::ranges::sort(segmentRefs);
            for (const auto &[sectionPlaylist, formerNode] : retiredFormers) {
                const auto [begin, end] = std::ranges::equal_range(segmentRefs, formerNode, {},
                    &std::pair<NodeId, NodeId>::first);
                requireRule(std::ranges::any_of(std::ranges::subrange(begin, end),
                    [&](const auto &entry) { return entry.second != sectionPlaylist; }), "MLB-RETIRED-FORMER");
            }
        }
        checkCollections();
        chain.last = BundleRecoveryPoint{std::string(chain.identity(generation)), digest};
        chain.profileSharing = sharing->enabled();
    }
}

// Index the same-key edges in both directions. Cross-key edges are reported
// as written; the cycle test operates on distinct directed pairs.
std::vector<ClaimDiagnostic> StrictRead::diagnostics()
{
    struct Row { std::string_view rule; NodeId child, parent; };
    std::pmr::vector<Row> rows(&memory);
    std::pmr::vector<ClaimArc> forward(&memory);
    for (std::size_t i = 0; i < assertions.size(); ++i) {
        checkpoint();
        const auto &child = assertions[i];
        for (auto at = child.parentsStart; at < child.parentsEnd; ++at) {
            const auto parent = assertionParents[at];
            const auto match = assertionByNode.find(parent);
            if (match == assertionByNode.end())
                continue;
            if (child.key != assertions[match->second].key)
                rows.push_back({"CLAIM-CROSS-KEY", child.node, parent});
            else
                forward.push_back({i, match->second});
        }
    }
    std::ranges::sort(forward);
    const auto duplicate = std::ranges::unique(forward);
    forward.erase(duplicate.begin(), duplicate.end());
    if (!forward.empty()) {
        const auto component = claimComponents(assertions.size(), forward, &memory, [&] { checkpoint(); });
        for (const auto [from, to] : forward)
            if (component[from] == component[to])
                rows.push_back({"CLAIM-CYCLE", assertions[from].node, assertions[to].node});
    }
    auto sorted = std::pmr::vector<Edit>(edits, &memory);
    std::ranges::sort(sorted, [](const Edit &a, const Edit &b) {
        return std::tie(a.edit, a.key) < std::tie(b.edit, b.key);
    });
    auto start = sorted.cbegin();
    while (start != sorted.cend()) {
        checkpoint();
        const auto end = std::ranges::find_if(start, sorted.cend(), [&](const Edit &edit) { return edit.edit != start->edit; });
        bool coherent = true;
        std::optional<Digest> value;
        const Edit *previous = nullptr;
        for (const auto &edit : std::ranges::subrange(start, end)) {
            coherent &= edit.provenance == start->provenance && (!previous || edit.key != previous->key)
                && (!value || !edit.value || value == edit.value);
            if (edit.value)
                value = edit.value;
            previous = &edit;
        }
        if (!coherent) {
            for (const auto &edit : std::ranges::subrange(start, end))
                rows.push_back({"CLAIM-EDIT-INCOHERENT", edit.node, edit.edit});
        }
        start = end;
    }
    // Account for publishing the owned result while the working facts still exist.
    std::size_t bytes = 0;
    for (const auto &row : rows)
        bytes += sizeof(ClaimDiagnostic) + row.rule.size() + identity(row.child).size() + identity(row.parent).size() + 3;
    memory.admit(bytes);
    std::vector<ClaimDiagnostic> result;
    result.reserve(rows.size());
    for (const auto &row : rows)
        result.push_back({std::string(row.rule), std::string(identity(row.child)), std::string(identity(row.parent))});
    std::ranges::sort(result);
    return result;
}

// A document that this pass cannot read ends the pass. The strict read refuses
// the same document, at the latest there, with its own rule.
void findRepeats(StrictRead &state, std::size_t ancestorCount, const ReaderOptions &options, const auto &streamAt)
{
    struct Identities final : RecordVisitor {
        StrictRead &state;
        explicit Identities(StrictRead &read) : state(read) {}
        void record(Carrier, RecordKind, const Value &body, ByteView) override
        {
            state.checkpoint();
            if (const auto id = textMember(body, "id"); !id.empty())
                state.repeats(id);
        }
        void finish(const Digest &) override {}
    } identities(state);
    try {
        for (std::size_t index = 1; index <= ancestorCount; ++index)
            traverseDocument(streamAt(index), options.structure, &identities);
    } catch (const CodecError &error) {
        if (oneOf(error.what(), "RESOURCE-REFUSED|CANCELLED|TRANSFORM-IO"))
            throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (...) {
    }
    state.repeatsKnown = true;
}

DocumentRead readSequence(std::size_t ancestorCount, ReaderOptions options, const auto &streamAt,
    RecordVisitor *observer = nullptr, bool bundle = false, std::optional<std::uint64_t> *remainingDecoded = nullptr)
try {
    StrictRead state(options);
    state.observer = observer;
    bundle |= ancestorCount != 0;
    auto &remaining = remainingDecoded ? *remainingDecoded : options.structure.decodedBudget;
    if (options.reopens && ancestorCount != 0)
        findRepeats(state, ancestorCount, options, streamAt);
    try {
        for (std::size_t index = 0; ; ++index) {
            Carrier carrier{};
            state.newest = index == ancestorCount;
            {
                Segment segment(state, options, bundle);
                struct Forward final : RecordVisitor {
                    Segment &strict;
                    RecordVisitor *observer;
                    Forward(Segment &segment, RecordVisitor *capture) : strict(segment), observer(capture) {}
                    void begin(Carrier carrier) override
                    {
                        if (observer)
                            observer->begin(carrier);
                    }
                    void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) override
                    {
                        if (kind != Trailer)
                            strict.record(carrier, kind, body, raw);
                        if (observer)
                            observer->record(carrier, kind, body, raw);
                    }
                    void finish(const Digest &digest) override
                    {
                        strict.finish(digest);
                        if (observer)
                            observer->finish(digest);
                    }
                } forward(segment, observer);
                options.structure.decodedBudget = remaining;
                carrier = traverseDocument(streamAt(index), options.structure, &forward, &remaining);
            }
            if (index == ancestorCount)
                return {carrier, state.diagnostics()};
            ++state.segment;
        }
    } catch (const CodecError &error) {
        if (oneOf(error.what(), "RESOURCE-REFUSED|CANCELLED|TRANSFORM-IO"))
            throw;
        if (bundle || std::string_view(error.what()) == "MLB-CHAIN")
            throw BundleChainError(error.what(), std::move(state.last));
        throw;
    }
} catch (const std::bad_alloc &) {
    throw CodecError("RESOURCE-REFUSED");
}

}

DocumentRead readObserved(std::size_t ancestorCount, ReaderOptions options,
    const std::function<std::istream &(std::size_t)> &streamAt, RecordVisitor *observer, bool bundle,
    std::optional<std::uint64_t> *remainingDecoded)
{
    return readSequence(ancestorCount, std::move(options), streamAt, observer, bundle, remainingDecoded);
}

void selectProjectionRecords(Carrier carrier, const Value &header, const ReaderOptions &options,
    std::span<const ByteView> records, std::span<std::uint8_t> selected, const std::function<void()> &checkpoint)
{
    StrictRead state(options);
    Segment segment(state, options, false);
    segment.startProjection(carrier, header);
    NodeList ids(&state.memory);
    ids.reserve(records.size());
    for (const auto raw : records) {
        checkpoint();
        const auto record = decodeRecord(raw, options.structure.recordValueBudget);
        const auto &[key, body] = std::get<Value::Map>(record.data).front();
        ids.push_back(segment.addProjectionRecord(recordKind(asText(key)), body));
    }
    if (carrier == Carrier::Mzt) {
        const auto anchor = state.root(state.intern(textMember(header, "playlist")));
        for (std::size_t i = 0; i < ids.size(); ++i)
            selected[i] = state.root(ids[i]) == anchor;
    } else {
        const auto tiers = segment.historyTiers();
        for (std::size_t i = 0; i < ids.size(); ++i)
            selected[i] = tiers[ids[i]] != Tier::None;
    }
}

void selectLinkHeads(const ReaderOptions &options, std::span<const ByteView> records,
    std::span<std::uint8_t> heads, const std::function<void()> &checkpoint)
{
    StrictRead state(options);
    Segment segment(state, options, false);
    std::pmr::vector<std::pair<NodeId, std::size_t>> ids(&state.memory);
    std::pmr::vector<std::pair<NodeId, NodeId>> claims(&state.memory);
    for (std::size_t i = 0; i < records.size(); ++i) {
        checkpoint();
        const auto record = decodeRecord(records[i], options.structure.recordValueBudget);
        const auto &body = std::get<Value::Map>(record.data).front().second;
        const auto id = segment.addProjectionRecord(Link, body);
        ids.emplace_back(id, i);
        for (const auto &parent : items(member(body, "supersedes")))
            claims.emplace_back(id, state.intern(asText(parent)));
        heads[i] = true;
    }
    auto diagnostics = state.diagnostics();
    std::pmr::set<std::pair<NodeId, NodeId>> voidEdges(&state.memory);
    for (const auto &row : diagnostics)
        voidEdges.emplace(state.intern(row.id), state.intern(row.parent));
    std::ranges::sort(ids);
    for (const auto &[child, parent] : claims) {
        if (!voidEdges.contains({child, parent})) {
            const auto match = std::ranges::lower_bound(ids, parent, {}, [](const auto &pair) { return pair.first; });
            if (match != ids.end() && match->first == parent)
                heads[match->second] = false;
        }
    }
}

DocumentRead readDocument(std::istream &input, ReaderOptions options,
    std::span<const std::reference_wrapper<std::istream>> ancestors)
{
    return readSequence(ancestors.size(), options, [&](std::size_t index) -> std::istream & {
        return index == ancestors.size() ? input : ancestors[index].get();
    });
}

DocumentRead readDocumentFile(const std::filesystem::path &input, ReaderOptions options,
    std::span<const std::filesystem::path> ancestors)
{
    std::ifstream stream;
    options.reopens = true;
    return readSequence(ancestors.size(), options, [&](std::size_t index) -> std::istream & {
        stream = std::ifstream(index == ancestors.size() ? input : ancestors[index], std::ios::binary);
        if (!stream)
            throw CodecError("FRAME-IO");
        return stream;
    });
}

}
