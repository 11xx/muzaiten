#include "AdapterViewInternal.h"

#include <ranges>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using Key = const AssertionKey *;

struct Witness {
    Witness(const Value &listen, std::pmr::memory_resource *memory)
        : recording(textMember(listen, "recording"), memory), withheld(marked(member(listen, "recording"))) {}

    std::pmr::string recording;
    bool withheld;
};

struct BindingDecision {
    explicit BindingDecision(TransformContext &context) : targets(&context.memory) {}
    ViewIdSet targets;
    std::string_view recording, basis, reason;
    bool ambiguous = false;

    void add(const BindingDecision &entry)
    {
        targets.insert_range(entry.targets);
        ambiguous |= entry.ambiguous || targets.size() > 1;
    }

    void output(ViewOutput &out) const
    {
        out.literal("{\"state\":");
        out.text(ambiguous ? "ambiguous" : targets.empty() ? "unbound" : "bound");
        out.literal(",\"recording\":");
        out.optionalText(recording);
        out.literal(",\"targets\":");
        out.ids(targets);
    }
};

class Bindings {
public:
    Bindings(AdapterViewGraph &view, TransformContext &owner)
        : graph(view), context(owner), recordings(view.aliases("same-as")), keys(&owner.memory)
    {
        const auto [first, last] = graph.links("listen-of");
        for (const auto &[relation, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            keys.emplace(key->fields[0], key);
        }
    }

    BindingDecision entry(std::string_view listen, const Witness &witness)
    {
        BindingDecision result(context);
        bool rejected = false;
        const auto wanted = recordings.canon(witness.recording);
        const auto [first, last] = keys.equal_range(listen);
        for (const auto &[id, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            const auto target = recordings.canon(key->fields[2]);
            const auto link = graph.link(*key);
            rejected |= link.negative && target == wanted;
            if (link.state == LinkState::Accepted || link.state == LinkState::Conflicted) {
                result.targets.emplace(target);
                result.ambiguous |= link.state == LinkState::Conflicted;
            }
        }
        if (!result.targets.empty()) {
            result.ambiguous |= result.targets.size() > 1;
            if (!result.ambiguous) {
                result.recording = *result.targets.begin();
                result.basis = "link";
            } else if (result.targets.size() == 1) {
                result.reason = "conflicted-link";
            }
        } else if (!wanted.empty() && !rejected) {
            result.targets.emplace(wanted);
            result.recording = witness.recording;
            result.basis = "witness";
        } else {
            result.reason = rejected ? "witness-rejected" : witness.withheld ? "witness-withheld" : "no-claim";
        }
        return result;
    }

private:
    AdapterViewGraph &graph;
    TransformContext &context;
    const ViewAliases &recordings;
    std::pmr::multimap<std::string_view, Key> keys;
};

void outputBinding(std::string_view listen, AdapterViewGraph &graph, ViewHoldings &holdings,
    ViewOutput &out, TransformContext &context)
{
    const auto held = holdings.find(listen);
    requireRule(held && held->first == Listen, "VIEW-UNHELD");
    Bindings bindings(graph, context);
    const auto members = viewMembers(graph.aliases("same-listen"), listen);
    const Witness witness(held->second, &context.memory);
    const auto entry = bindings.entry(listen, witness);

    BindingDecision component(context);
    for (const auto id : members) {
        if (id == listen) {
            component.add(entry);
        } else {
            const auto other = holdings.find(id);
            requireRule(other && other->first == Listen, "ADAPTER-STATE");
            const Witness otherWitness(other->second, &context.memory);
            const auto decision = bindings.entry(id, otherWitness);
            // A standalone witness ID is owned by the decoded listen.
            for (const auto target : decision.targets)
                component.targets.emplace(graph.retain(target));
            component.ambiguous |= decision.ambiguous || component.targets.size() > 1;
        }
    }
    if (!component.ambiguous && !component.targets.empty())
        component.recording = *component.targets.begin();

    out.literal("{\"entry\":");
    entry.output(out);
    out.literal(",\"basis\":");
    out.optionalText(entry.basis);
    out.literal(",\"reason\":");
    out.optionalText(entry.reason);
    out.literal("},\"component\":");
    component.output(out);
    out.literal(",\"members\":");
    out.ids(members);
    out.literal("}}");
}

struct CountRequest {
    CountRequest(const Value &body, bool bulk, TransformContext &context)
        : histories(&context.memory)
    {
        checkFields(body, bulk ? "view|listener|histories|policy|trust"
            : "view|listener|histories|policy|trust|recording", requestRule);
        listener = requireId(member(body, "listener"), "listener");
        policy = requireText(member(body, "policy"));
        requireRule(!policy.empty(), requestRule);
        if (const auto *wanted = member(body, "recording"))
            recording = requireId(wanted, "recording");
        const auto *selection = member(body, "histories");
        all = text(selection) == "all";
        if (!all) {
            requireRule(get<Value::Array>(selection), requestRule);
            for (const auto &history : items(selection))
                histories.emplace(requireId(&history, "history"));
        }
    }

    std::string_view listener, policy, recording;
    ViewIdSet histories;
    bool all;
};

struct ScopedListen {
    ScopedListen(const Value &body, bool inScope, std::pmr::memory_resource *memory)
        : witness(body, memory), selected(inScope) {}
    Witness witness;
    bool selected;
    unsigned qualifications = 0;
};

enum Bucket {
    Counted, Merged, Ambiguous, Unqualified, Unknown, OutOfScope,
    ExclusionConflict, Excluded, Elsewhere, Unbound, BucketCount
};
constexpr std::string_view bucketNames[]{
    "counted", "merged", "ambiguous_binding", "unqualified", "unknown_qualification",
    "out_of_scope", "exclusion_conflict", "excluded", "bound_elsewhere", "unbound"
};
using Buckets = std::array<std::size_t, BucketCount>;

void increment(Buckets &buckets, Bucket bucket, std::size_t size)
{
    if (bucket == Counted) {
        ++buckets[Counted];
        buckets[Merged] += size - 1;
    } else {
        buckets[bucket] += size;
    }
}

void outputBuckets(ViewOutput &out, const Buckets &buckets, unsigned size, std::string_view separator)
{
    for (unsigned i = 0; i < size; ++i) {
        out.literal(separator);
        out.text(bucketNames[i]);
        out.literal(":");
        out.number(buckets[i]);
        separator = ",";
    }
}

class Counts {
public:
    Counts(const CountRequest &query, const ViewTrust &trustPolicy, AdapterViewGraph &view,
        ViewHoldings &store, TransformContext &owner)
        : request(query), trust(trustPolicy), graph(view), holdings(store), context(owner),
          historyIds(&owner.memory), universe(&owner.memory), counted(&owner.memory) {}

    void load()
    {
        const auto &aliases = graph.aliases("same-listener");
        const auto owner = aliases.canon(request.listener);
        const auto addHistory = [&](const Value &body) {
            const auto listener = textMember(body, "listener");
            if (aliases.canon(listener) == owner) {
                const auto id = textMember(body, "id");
                historyIds.emplace(id);
                graph.rememberHistory(id, listener);
            }
        };
        const auto addListen = [&](const Value &body) {
            const auto history = textMember(body, "history");
            if (historyIds.contains(history)) {
                const auto id = textMember(body, "id");
                universe.try_emplace(std::pmr::string(id, &context.memory), body,
                    request.all || request.histories.contains(history), &context.memory);
                graph.rememberListen(id, history);
            }
        };
        if (holdings.indexed()) {
            for (const auto listener : viewMembers(aliases, request.listener))
                holdings.scanAnchor(History, listener, addHistory);
            for (const auto &history : historyIds)
                holdings.scanAnchor(Listen, history, addListen);
        } else {
            holdings.scan(History, addHistory);
            holdings.scan(Listen, addListen);
        }
        if (request.policy != "none") {
            holdings.scan(Evidence, [&](const Value &body) {
                if (textMember(body, "kind") != "qualified/1" || !trust.admits(textMember(body, "origin")))
                    return;
                const auto entry = universe.find(textMember(body, "subject"));
                const auto *value = member(body, "value");
                const auto *answer = get<bool>(member(value, "qualified"));
                if (entry != universe.end() && answer && text(member(value, "policy")) == request.policy)
                    entry->second.qualifications |= *answer ? 1U : 2U;
            });
        }
    }

    void aggregate(bool bulk, ViewOutput &out)
    {
        const auto &plays = graph.aliases("same-listen");
        const auto wanted = request.recording.empty() ? std::string_view{}
            : graph.aliases("same-as").canon(request.recording);
        std::optional<Bindings> bindings;
        if (bulk || !wanted.empty())
            bindings.emplace(graph, context);
        Buckets buckets{};
        std::pmr::map<std::string_view, Buckets> rows(&context.memory);
        for (const auto &[id, listen] : universe) {
            context.checkpoint();
            const std::string_view memberId = id;
            const auto members = viewMembers(plays, memberId);
            if (members.front() != id)
                continue;

            // Selection controls how many entries the component contributes.
            // Its evidence and witnesses come from every member.
            std::size_t size = 0;
            unsigned qualifications = 0;
            for (const auto member : members) {
                context.checkpoint();
                const auto &entry = universe.find(member)->second;
                size += entry.selected;
                qualifications |= entry.qualifications;
            }
            buckets[OutOfScope] += members.size() - size;
            if (!size)
                continue;
            const auto exclusion = excluded(members);
            if (exclusion != Counted) {
                buckets[exclusion] += size;
                continue;
            }

            auto bucket = Counted;
            if (request.policy != "none" && qualifications != 1)
                bucket = qualifications == 2 ? Unqualified : Unknown;
            if (bindings) {
                BindingDecision binding(context);
                for (const auto member : members)
                    binding.add(bindings->entry(member, universe.find(member)->second.witness));
                if (bulk) {
                    for (const auto target : binding.targets)
                        increment(rows[target], binding.ambiguous ? Ambiguous : bucket, size);
                    continue;
                }
                if (binding.targets.empty())
                    bucket = Unbound;
                else if (!binding.targets.contains(wanted))
                    bucket = Elsewhere;
                else if (binding.ambiguous)
                    bucket = Ambiguous;
            }
            increment(buckets, bucket, size);
            if (bucket == Counted)
                counted.emplace(members.front(), size);
        }
        out.literal("{\"universe\":");
        out.number(universe.size());
        if (bulk) {
            out.literal(",\"recordings\":");
            out.array(rows, [&](const auto &row) {
                out.literal("{\"recording\":");
                out.text(row.first);
                outputBuckets(out, row.second, OutOfScope, ",");
                out.literal("}");
            });
        } else {
            outputCount(out, buckets, plays);
        }
        out.literal("}");
    }

private:
    Bucket excluded(std::span<const std::string_view> members)
    {
        const auto &listeners = graph.aliases("same-listener");
        const auto owner = listeners.canon(request.listener);
        ViewRevisions heads(&context.memory), revisions(&context.memory);
        for (const auto member : members) {
            const auto [first, last] = graph.annotations(member, "excluded/1");
            for (const auto &[group, key] : std::ranges::subrange(first, last)) {
                context.checkpoint();
                if (listeners.canon(key->fields[0]) != owner)
                    continue;
                heads.append_range(graph.heads(*key));
                for (const auto index : graph.keyedRevisions(*key)) {
                    if (trust.admits(graph.revision(index).origin))
                        revisions.push_back(index);
                }
            }
        }
        if (heads.empty())
            return Counted;
        std::ranges::sort(heads, [&](auto a, auto b) { return graph.less(a, b); });
        bool set = false, cleared = false;
        for (const auto &group : graph.logicalHeads(revisions, heads)) {
            const auto state = graph.revision(group.back()).state;
            set |= state == "set";
            cleared |= state == "cleared";
        }
        return set ? (cleared ? ExclusionConflict : Excluded) : Counted;
    }

    void outputCount(ViewOutput &out, const Buckets &buckets, const ViewAliases &plays)
    {
        ViewIdSet touching(&context.memory);
        std::pmr::map<std::string_view, std::string_view> rules(&context.memory);
        std::pmr::vector<std::pair<Key, std::string_view>> inert(&context.memory);
        std::size_t edges = 0;
        const auto [first, last] = graph.links("same-listen");
        for (const auto &[relation, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            const auto [a, name, b] = key->fields;
            if (!universe.contains(a) && !universe.contains(b))
                continue;
            if (const auto reason = graph.inertReason(*key); !reason.empty())
                inert.emplace_back(key, reason);
            const auto ca = plays.canon(a), cb = plays.canon(b);
            if (graph.link(*key).state == LinkState::Candidate && ca != cb
                && counted.contains(ca) && counted.contains(cb)) {
                ++edges;
                touching.emplace(ca);
                touching.emplace(cb);
            }
            const auto component = counted.find(ca);
            if (component != counted.end() && component->second > 1 && graph.linkEffective(*key)) {
                auto &rule = rules[ca];
                for (const auto index : graph.heads(*key)) {
                    auto next = graph.revision(index).rule;
                    if (next.empty())
                        next = "undeclared";
                    rule = rule.empty() || rule == next ? next : "mixed";
                }
            }
        }
        const auto &aliases = graph.aliases("same-listener");
        const auto former = aliases.beforeDissolution(request.listener);
        const auto inListenerScope = [&](std::string_view id) {
            return id == request.listener || std::ranges::binary_search(former, id);
        };
        const auto [begin, end] = graph.links("same-listener");
        for (const auto &[relation, key] : std::ranges::subrange(begin, end)) {
            context.checkpoint();
            if (inListenerScope(key->fields[0]) || inListenerScope(key->fields[2])) {
                if (const auto reason = graph.inertReason(*key); !reason.empty())
                    inert.emplace_back(key, reason);
            }
        }
        std::ranges::sort(inert, {}, [](const auto &row) { return row.first->fields; });
        std::pmr::map<std::string_view, std::size_t> byRule(&context.memory);
        for (const auto &[component, rule] : rules)
            byRule[rule] += counted.at(component) - 1;

        out.literal(",\"buckets\":{");
        outputBuckets(out, buckets, BucketCount, {});
        out.literal("},\"merged_by_rule\":{");
        std::string_view separator;
        for (const auto &[rule, size] : byRule) {
            out.literal(separator);
            out.text(rule);
            out.literal(":");
            out.number(size);
            separator = ",";
        }
        out.literal("},\"candidate_edges\":");
        out.number(edges);
        out.literal(",\"candidate_components\":");
        out.number(touching.size());
        out.literal(",\"inert_links\":");
        out.array(inert, [&](const auto &row) {
            out.literal("{\"key\":");
            out.ids(row.first->fields);
            out.literal(",\"reason\":");
            out.text(row.second);
            out.literal("}");
        });
        ViewIds ignored(&context.memory);
        for (const auto history : request.histories) {
            if (!historyIds.contains(history))
                ignored.push_back(history);
        }
        out.literal(",\"ignored_histories\":");
        out.ids(ignored);
    }

    const CountRequest &request;
    const ViewTrust &trust;
    AdapterViewGraph &graph;
    ViewHoldings &holdings;
    TransformContext &context;
    std::pmr::set<std::pmr::string, std::less<>> historyIds;
    std::pmr::map<std::pmr::string, ScopedListen, std::less<>> universe;
    std::pmr::map<std::string_view, std::size_t> counted;
};

}

void outputListenView(std::string_view name, const Value &request, const ViewTrust &trust,
    AdapterViewGraph &graph, ViewHoldings &holdings, ViewOutput &out, TransformContext &context)
{
    if (name == "binding") {
        checkFields(request, "view|listen|trust", requestRule);
        const auto listen = requireId(member(request, "listen"), "listen");
        graph.loadAssertions(Link);
        graph.resolve();
        return outputBinding(listen, graph, holdings, out, context);
    }
    const bool bulk = name == "recording-counts";
    const CountRequest selection(request, bulk, context);
    graph.loadAssertions(Link);
    graph.loadAssertions(Annotation);
    graph.resolve();
    Counts counts(selection, trust, graph, holdings, context);
    counts.load();
    counts.aggregate(bulk, out);
}

}
