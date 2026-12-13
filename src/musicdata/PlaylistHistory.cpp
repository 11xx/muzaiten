#include "PlaylistHistory.h"

#include <algorithm>
#include <numeric>
#include <unordered_map>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using Index = std::uint64_t;
using Boundary = std::optional<Index>;

Index uintValue(const Value &value)
{
    return std::get<Index>(value.data);
}

Index number(const Value &value, std::string_view key)
{
    return uintValue(*member(value, key));
}

Boundary optionalNumber(const Value &value, std::string_view key)
{
    const auto *entry = get<Index>(member(value, key));
    return entry ? Boundary(*entry) : std::nullopt;
}

void readIndexes(std::pmr::vector<Index> &dest, const Value *input)
{
    const auto &values = items(input);
    dest.reserve(values.size());
    for (const auto &value : values)
        dest.push_back(uintValue(value));
}

Digest attributes(const Value &body)
{
    Sha256 hash;
    for (const auto field : {"at", "extensions"}) {
        if (const auto *value = member(body, field)) {
            hash.addText(field);
            hash.add(valueDigest(*value));
        }
    }
    return hash.finish();
}

std::pmr::vector<Index> membership(const std::pmr::vector<Index> &order, std::size_t limit,
    const char *rule)
{
    auto sorted = std::pmr::vector<Index>(order, order.get_allocator());
    std::ranges::sort(sorted);
    requireRule(sorted.empty() || (sorted.back() < limit
        && std::ranges::adjacent_find(sorted) == sorted.end()), rule);
    return sorted;
}

constexpr std::string_view revisionFields[]{
    "version", "proposal", "occurrence", "below", "sort", "ordering", "previous", "restored"
};

enum class Cause { First, Snapshot, Apply, Move, Restore, Remove, Reorder, Ordering, Undo };

struct CauseRule {
    std::string_view name;
    Cause cause;
    std::string_view required, optional;
};

constexpr CauseRule causes[]{
    {"first-source-version", Cause::First, "version", {}},
    {"snapshot", Cause::Snapshot, {}, {}},
    {"apply", Cause::Apply, "version|proposal", {}},
    {"move", Cause::Move, "occurrence", "below"},
    {"restore", Cause::Restore, "occurrence", "below"},
    {"remove", Cause::Remove, "occurrence", {}},
    {"reorder", Cause::Reorder, "sort", {}},
    {"ordering", Cause::Ordering, "ordering|previous", {}},
    {"undo", Cause::Undo, "restored", {}},
};

bool concreteRevisionEquals(const Value &value, const RevisionIdentity &current)
{
    if (const auto *spelling = get<std::string>(&value)) {
        const auto *expected = std::get_if<std::string>(&current);
        return expected && *expected == *spelling;
    }
    if (const auto *bytes = get<Bytes>(&value)) {
        const auto *expected = std::get_if<Digest>(&current);
        return expected && std::ranges::equal(*expected, *bytes);
    }
    return true;
}

}

struct PlaylistHistory::Version {
    Version(NodeId id, Boundary after, Digest extra, std::pmr::memory_resource *resource)
        : node(id), boundary(after), attrs(extra), observed(resource), members(resource) {}
    NodeId node;
    Boundary boundary;
    Digest attrs;
    Indexes observed, members;
};

struct PlaylistHistory::Saved {
    struct Segment { Index start; Index length; }; // Zero length represents a literal.
    Saved(NodeId id, Cause why, Digest extra, std::pmr::memory_resource *resource)
        : node(id), cause(why), attrs(extra), segments(resource), members(resource),
          sort(resource), ordering(resource), previous(resource) {}
    NodeId node;
    Cause cause;
    Digest attrs;
    std::pmr::vector<Segment> segments;
    Indexes members;
    Boundary version, proposal, occurrence, below, restored;
    std::pmr::string sort, ordering, previous;
};

struct PlaylistHistory::Trace {
    struct Episode { NodeId node; Boundary version, revision, closed; };
    struct Added { Index episode, version, position; };
    explicit Trace(std::pmr::memory_resource *resource) : episodes(resource), added(resource) {}
    std::pmr::vector<Episode> episodes;
    std::pmr::vector<Added> added;
};

struct PlaylistHistory::Proposal {
    enum class ChangeKind { Addition, Absence, Move };
    struct Change { ChangeKind kind; Index place; Boundary below, applied; };
    Proposal(NodeId id, Index source, Index baseRevision, Digest extra, std::pmr::memory_resource *resource)
        : node(id), version(source), base(baseRevision), attrs(extra), changes(resource) {}
    NodeId node;
    Index version, base;
    Digest attrs;
    std::pmr::vector<Change> changes;
};

PlaylistHistory::PlaylistHistory(const Value &header, NodeId owner, HistoryLinks &graph,
    std::pmr::memory_resource *resource, const std::optional<RevisionIdentity> &current)
    : playlist(owner), links(graph), memory(resource),
      headerRevision(textMember(header, "revision"), resource),
      headerOrdering(textMember(header, "ordering"), resource),
      sourceCount(items(member(header, "sources")).size()), mode(Mode::None),
      places(resource), versions(resource), revisions(resource), traces(resource),
      proposals(resource), bindingTuple(resource), lastAppearance(resource)
{
    if (const auto *hash = get<Bytes>(member(header, "revision"))) {
        requireRule(hash->size() == Digest{}.size(), "PRIV-CONTENT-HASH");
        std::ranges::copy(*hash, declaredContent.emplace().begin());
    }
    if (const auto *flag = get<bool>(member(header, "retired")))
        retired = *flag;
    if (const auto *selection = get<std::string>(member(header, "history"))) {
        requireRule(oneOf(*selection, "orders|full"), "HIST-UNDECLARED");
        mode = *selection == "orders" ? Mode::Orders : Mode::Full;
    }
    if (const auto *base = member(header, "base_revision"); base && current)
        requireRule(concreteRevisionEquals(*base, *current), "PRECONDITION-STALE");
}

PlaylistHistory::~PlaylistHistory() = default;

void PlaylistHistory::addPlace(RecordKind kind, const Value &body, NodeId node)
{
    if (const auto *source = member(member(body, "source"), "source"))
        requireRule(uintValue(*source) < sourceCount, "OCC-SOURCE-INDEX");
    if (kind == Former) {
        requireRule(retired || mode != Mode::None, "HIST-UNDECLARED");
        if (places.size() > currentCount)
            requireRule(links.identity(places.back()) < links.identity(node), "HIST-FORMER-ORDER");
    } else {
        ++currentCount;
    }
    // Current places need no history index in a historyless document.
    if (retired || mode != Mode::None)
        places.push_back(node);
    links.connect(playlist, node);
}

void PlaylistHistory::recordVersion(const Value &body, NodeId node)
{
    auto &version = versions.emplace_back(node, optionalNumber(body, "after_revision"), attributes(body), memory);
    readIndexes(version.observed, member(body, "observed"));
    for (const auto &index : items(member(body, "sources")))
        requireRule(uintValue(index) < sourceCount, "HIST-VERSION-REF");
}

void PlaylistHistory::recordRevision(const Value &body, NodeId node)
{
    constexpr auto rule = "HIST-CAUSE-MEMBERS";
    const auto found = std::ranges::find(causes, textMember(body, "cause"), &CauseRule::name);
    requireRule(found != std::end(causes), rule);
    const bool opening = found->cause == Cause::First || found->cause == Cause::Snapshot;
    requireRule(opening == revisions.empty(), "HIST-FIRST-CAUSE");
    requireRule(found->cause != Cause::Snapshot || mode == Mode::Orders, "HIST-SNAPSHOT-SCOPE");
    for (const auto field : revisionFields) {
        const bool required = oneOf(field, found->required);
        const bool present = member(body, field) != nullptr;
        requireRule((!required || present) && (!present || required || field == found->optional), rule);
    }
    auto &saved = revisions.emplace_back(node, found->cause, attributes(body), memory);
    saved.version = optionalNumber(body, "version");
    saved.proposal = optionalNumber(body, "proposal");
    saved.occurrence = optionalNumber(body, "occurrence");
    saved.below = optionalNumber(body, "below");
    saved.restored = optionalNumber(body, "restored");
    saved.ordering = textMember(body, "ordering");
    saved.previous = textMember(body, "previous");
    if (const auto *sort = member(body, "sort")) {
        requireRule(isReorderSort(*sort), rule);
        saved.sort = asText(*sort);
    }
    const auto &segments = items(member(body, "order"));
    saved.segments.reserve(segments.size());
    for (const auto &item : segments) {
        if (const auto *tuple = get<Value::Array>(&item)) {
            requireRule(uintValue((*tuple)[1]) > 0, "HIST-SEGMENTS");
            saved.segments.push_back({uintValue((*tuple)[0]), uintValue((*tuple)[1])});
        } else {
            saved.segments.push_back({uintValue(item), 0});
        }
    }
}

void PlaylistHistory::recordTrace(const Value &body)
{
    requireRule(number(body, "occurrence") == traces.size(), "HIST-TRACE-COUNT");
    auto &trace = traces.emplace_back(memory);
    const auto &episodes = items(member(body, "episodes"));
    requireRule(!episodes.empty(), "HIST-EPISODE");
    trace.episodes.reserve(episodes.size());
    for (const auto &episode : episodes) {
        const auto node = links.identify(textMember(episode, "id"), "episode");
        trace.episodes.push_back({node, optionalNumber(episode, "version"),
            optionalNumber(episode, "revision"), optionalNumber(episode, "closed")});
    }
    const auto &added = items(member(body, "added_at"));
    trace.added.reserve(added.size());
    for (const auto &entry : added)
        trace.added.push_back({number(entry, "episode"), number(entry, "version"), number(entry, "position")});
}

void PlaylistHistory::recordProposal(const Value &body, NodeId node)
{
    const auto version = number(body, "version");
    requireRule(proposals.empty() || proposals.back().version < version, "HIST-PROPOSAL");
    auto &proposal = proposals.emplace_back(node, version, number(body, "base"), attributes(body), memory);
    const auto &changes = items(member(body, "changes"));
    proposal.changes.reserve(changes.size());
    for (const auto &change : changes) {
        const auto kind = textMember(change, "kind");
        requireRule(oneOf(kind, "addition|absence|move"), "HIST-CHANGE-KIND");
        const auto choice = kind == "addition" ? Proposal::ChangeKind::Addition
            : kind == "absence" ? Proposal::ChangeKind::Absence : Proposal::ChangeKind::Move;
        proposal.changes.push_back({choice, number(change, "occurrence"), optionalNumber(change, "below"),
            optionalNumber(change, "applied")});
    }
}

void PlaylistHistory::recordBinding(const Value &body)
{
    // The tuple is three short schema values or bounded text members of this record.
    Bytes tuple{0x83};
    bool withheld = false;
    for (const auto name : {"service", "account", "key"}) {
        const auto *field = member(body, name);
        withheld |= marked(field);
        const auto bytes = field ? encodeRecord(*field) : Bytes{0xf6};
        tuple.insert(tuple.end(), bytes.begin(), bytes.end());
    }
    const auto digest = valueDigest(body);
    const auto order = std::lexicographical_compare_three_way(tuple.begin(), tuple.end(),
        bindingTuple.begin(), bindingTuple.end());
    requireRule(order > 0 || (order == 0 && digest >= bindingDigest), "REC-SORT");
    requireRule(order != 0 || withheld, "HIST-BINDING-DUP");
    bindingTuple.assign(tuple.begin(), tuple.end());
    bindingDigest = digest;
}

void PlaylistHistory::addControl(RecordKind kind, const Value &body, NodeId node)
{
    requireRule(mode == Mode::Full || (mode == Mode::Orders && kind == Revision), "HIST-UNDECLARED");
    switch (kind) {
    case RecordKind::Version: recordVersion(body, node); break;
    case Revision: recordRevision(body, node); break;
    case RecordKind::Trace: recordTrace(body); break;
    case RecordKind::Proposal: recordProposal(body, node); break;
    case Baseline:
        requireRule(!baseline, "HIST-BASELINE");
        readIndexes(baseline.emplace(memory), member(body, "order"));
        break;
    case Binding: recordBinding(body); break;
    default: break;
    }
}

void PlaylistHistory::startMeaning(Sha256 &hash, std::string_view kind, const Digest &attrs) const
{
    hash.addText(kind);
    hash.addText(links.identity(playlist));
    hash.add(attrs);
}

void PlaylistHistory::hashPlace(Sha256 &hash, Index place) const
{
    hash.addText(links.identity(places[place]));
}

void PlaylistHistory::checkVersions(std::pmr::vector<bool> &used)
{
    Boundary last;
    for (auto &version : versions) {
        requireRule((!version.boundary || *version.boundary < revisions.size())
            && version.boundary >= last, "HIST-CHRONOLOGY");
        last = version.boundary;
        version.members = membership(version.observed, places.size(), "HIST-VERSION-REF");
        Sha256 meaning;
        startMeaning(meaning, "version", version.attrs);
        for (const auto place : version.observed) {
            used[place] = true;
            links.connect(version.node, places[place]);
            hashPlace(meaning, place);
        }
        links.meaning(version.node, meaning.finish());
    }
}

void PlaylistHistory::checkRevisions(std::pmr::vector<bool> &used)
{
    constexpr auto causeRule = "HIST-CAUSE-MEMBERS";
    constexpr auto segmentRule = "HIST-SEGMENTS";
    Indexes previous(memory), order(memory);
    std::pmr::vector<bool> hadPlace(places.size(), false, memory);
    std::string_view lastOrdering;
    for (std::size_t n = 0; n < revisions.size(); ++n) {
        auto &saved = revisions[n];
        if (saved.version) {
            requireRule(*saved.version < versions.size(), "HIST-VERSION-REF");
            requireRule(versions[*saved.version].boundary < Boundary(n), "HIST-CHRONOLOGY");
        }
        requireRule(!saved.occurrence || *saved.occurrence < places.size(), causeRule);
        requireRule(!saved.below || (*saved.below < places.size() && saved.below != saved.occurrence), causeRule);
        requireRule(!saved.restored || *saved.restored < n, causeRule);
        requireRule(!saved.proposal || *saved.proposal < proposals.size(), "HIST-PROPOSAL");

        order.clear();
        Boundary runEnd;
        for (const auto [start, length] : saved.segments) {
            if (length) {
                requireRule(start < previous.size() && length <= previous.size() - start
                    && runEnd != start && length <= places.size() - order.size(), segmentRule);
                using Difference = Indexes::difference_type;
                const auto begin = previous.begin() + static_cast<Difference>(start);
                order.insert(order.end(), begin, begin + static_cast<Difference>(length));
                runEnd = start + length;
            } else {
                requireRule(start < places.size() && !hadPlace[start]
                    && order.size() < places.size(), segmentRule);
                order.push_back(start);
                runEnd.reset();
            }
        }
        saved.members = membership(order, places.size(), segmentRule);
        if (saved.cause == Cause::First)
            requireRule(order == versions[*saved.version].observed, "HIST-CAUSE-ORDER");
        if (saved.cause == Cause::Ordering) {
            requireRule(order == previous && saved.ordering != saved.previous
                && (lastOrdering.empty() || saved.previous == lastOrdering), "HIST-ORDERING");
            lastOrdering = saved.ordering;
        }
        Sha256 meaning;
        startMeaning(meaning, "revision", saved.attrs);
        const bool opening = saved.cause == Cause::First || saved.cause == Cause::Snapshot;
        meaning.addText(opening ? "opening" : std::ranges::find(causes, saved.cause, &CauseRule::cause)->name);
        meaning.addIndex(order.size());
        for (const auto place : order) {
            used[place] = true;
            lastAppearance[place] = n;
            links.connect(saved.node, places[place]);
            hashPlace(meaning, place);
        }
        if (saved.version) {
            links.connect(saved.node, versions[*saved.version].node);
            if (!opening)
                meaning.addText(links.identity(versions[*saved.version].node));
        }
        if (saved.proposal)
            meaning.addText(links.identity(proposals[*saved.proposal].node));
        if (saved.occurrence)
            hashPlace(meaning, *saved.occurrence);
        if (saved.below)
            hashPlace(meaning, *saved.below);
        if (saved.restored)
            meaning.addText(links.identity(revisions[*saved.restored].node));
        meaning.addText(saved.sort);
        meaning.addText(saved.ordering);
        meaning.addText(saved.previous);
        links.meaning(saved.node, meaning.finish());
        if (n)
            links.connect(saved.node, revisions[n - 1].node);
        for (const auto place : previous)
            hadPlace[place] = false;
        for (const auto place : order)
            hadPlace[place] = true;
        previous.swap(order);
    }
    if (!lastOrdering.empty() && !headerOrdering.empty())
        requireRule(lastOrdering == headerOrdering, "HIST-ORDERING");
    links.connect(revisions.back().node, playlist);
    requireRule(links.identity(revisions.back().node) == headerRevision && previous.size() == currentCount
        && std::ranges::is_sorted(previous) && (previous.empty() || previous.back() == currentCount - 1),
        "HIST-NEWEST");
    for (auto place = currentCount; place < places.size(); ++place)
        requireRule(used[place], "HIST-FORMER-UNNAMED");
}

void PlaylistHistory::checkTraces()
{
    constexpr auto rule = "HIST-EPISODE";
    requireRule(traces.size() == places.size(), "HIST-TRACE-COUNT");
    for (std::size_t place = 0; place < traces.size(); ++place) {
        const auto &trace = traces[place];
        Boundary lastClose;
        for (std::size_t n = 0; n < trace.episodes.size(); ++n) {
            const auto &episode = trace.episodes[n];
            requireRule(episode.version.has_value() != episode.revision.has_value(), rule);
            Boundary opening;
            NodeId opener;
            if (episode.version) {
                requireRule(*episode.version < versions.size(), rule);
                const auto &version = versions[*episode.version];
                requireRule(std::ranges::binary_search(version.members, place), rule);
                opening = version.boundary;
                opener = version.node;
                requireRule(opening >= lastClose, "HIST-CHRONOLOGY");
            } else {
                opening = episode.revision;
                requireRule(*opening < revisions.size() && opening > lastClose
                    && std::ranges::binary_search(revisions[*opening].members, place), rule);
                opener = revisions[*opening].node;
            }
            if (episode.closed) {
                requireRule(*episode.closed < revisions.size() && episode.closed > opening
                    && !std::ranges::binary_search(revisions[*episode.closed].members, place), rule);
            } else {
                requireRule(n + 1 == trace.episodes.size()
                    && (place < currentCount || (episode.version && lastAppearance[place] <= opening)), rule);
            }
            lastClose = episode.closed;
            links.connect(places[place], episode.node);
            Sha256 meaning;
            startMeaning(meaning, "episode", {});
            hashPlace(meaning, place);
            meaning.addText(links.identity(opener));
            links.meaning(episode.node, meaning.finish());
        }
        requireRule(place >= currentCount || !trace.episodes.back().closed, rule);
        for (const auto &added : trace.added) {
            const auto [episode, version, position] = added;
            requireRule(episode < trace.episodes.size() && version < versions.size() && position > 0
                && position <= versions[version].observed.size()
                && versions[version].observed[position - 1] == place, "HIST-ADDED-AT");
        }
    }
}

void PlaylistHistory::checkProposals()
{
    constexpr auto rule = "HIST-PROPOSAL";
    std::pmr::vector<bool> applied(revisions.size(), false, memory);
    for (std::size_t n = 0; n < proposals.size(); ++n) {
        const auto &proposal = proposals[n];
        requireRule(proposal.version < versions.size() && proposal.base < revisions.size(), rule);
        const auto &version = versions[proposal.version];
        const auto &base = revisions[proposal.base];
        Sha256 meaning;
        startMeaning(meaning, "proposal", proposal.attrs);
        meaning.addText(links.identity(version.node));
        meaning.addText(links.identity(base.node));
        for (const auto &change : proposal.changes) {
            using enum Proposal::ChangeKind;
            const bool inSource = std::ranges::binary_search(version.members, change.place);
            const bool inBase = std::ranges::binary_search(base.members, change.place);
            const bool fit = change.kind == Addition ? inSource && !inBase
                : change.kind == Absence ? inBase && !inSource : inSource && inBase;
            requireRule(change.place < places.size() && fit
                && (!change.below || (change.kind != Absence && *change.below < places.size()
                    && *change.below != change.place)), "HIST-CHANGE-KIND");
            if (change.applied) {
                requireRule(*change.applied < revisions.size() && *change.applied > proposal.base, rule);
                const auto &revision = revisions[*change.applied];
                requireRule(revision.cause == Cause::Apply && revision.proposal == n
                    && revision.version == proposal.version, rule);
                applied[*change.applied] = true;
            }
            meaning.addIndex(static_cast<unsigned>(change.kind));
            hashPlace(meaning, change.place);
            meaning.addIndex(change.below.has_value());
            if (change.below)
                hashPlace(meaning, *change.below);
        }
        links.meaning(proposal.node, meaning.finish());
    }
    for (std::size_t n = 0; n < revisions.size(); ++n)
        requireRule(revisions[n].cause != Cause::Apply || applied[n], rule);
}

void PlaylistHistory::finish()
{
    if (mode != Mode::None) {
        requireRule(!revisions.empty(), "HIST-NEWEST");
        std::pmr::vector<bool> used(places.size(), false, memory);
        lastAppearance.resize(places.size());
        checkVersions(used);
        checkRevisions(used);
        if (mode == Mode::Full) {
            requireRule(baseline.has_value(), "HIST-BASELINE");
            membership(*baseline, places.size(), "HIST-BASELINE");
            checkTraces();
            checkProposals();
        }
    }
    if (declaredContent)
        requireRule(*declaredContent == content.finish(), "PRIV-CONTENT-HASH");
}

}
