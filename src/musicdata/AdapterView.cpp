#include "AdapterView.h"

#include "AdapterViewGraph.h"
#include "TransformRecords.h"
#include "Twin.h"
#include "TypeId.h"

#include <algorithm>
#include <ranges>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
constexpr auto requestRule = "VIEW-REQUEST";
constexpr auto selectionRule = "VIEW-SELECTION";

void checkFields(const Value &object, std::string_view allowed, const char *rule)
{
    const auto *map = get<Value::Map>(&object);
    requireRule(map && std::ranges::all_of(*map, [&](const auto &field) {
        return oneOf(asText(field.first), allowed);
    }), rule);
}

std::string_view requireText(const Value *field, const char *rule = requestRule)
{
    const auto *value = get<std::string>(field);
    requireRule(value, rule);
    return *value;
}

std::string_view requireId(const Value *field, std::string_view kind = {}, const char *rule = requestRule)
{
    const auto id = requireText(field, rule);
    try {
        const auto parsed = TypeId::parse(id);
        requireRule(!parsed.prefix.empty() && (kind.empty() || parsed.prefix == kind), rule);
    } catch (const CodecError &) {
        throw CodecError(rule);
    }
    return id;
}

auto originList(const Value *field, const char *rule)
{
    const auto *array = get<Value::Array>(field);
    requireRule(array, rule);
    std::vector<std::string_view> ordered;
    ordered.reserve(array->size());
    for (const auto &value : *array)
        ordered.push_back(requireId(&value, "origin", rule));
    return ordered;
}

ViewTrust readTrust(const Value *value)
{
    constexpr auto rule = "VIEW-TRUST";
    if (!value)
        return {};
    checkFields(*value, "all|origins", rule);
    const auto &fields = std::get<Value::Map>(value->data);
    requireRule(fields.size() == 1, rule);
    if (const auto *all = get<bool>(member(*value, "all")); all && *all)
        return {};

    ViewTrust result;
    auto &origins = result.origins.emplace();
    for (const auto origin : originList(member(*value, "origins"), rule))
        requireRule(origins.emplace(origin).second, rule);
    return result;
}

struct ActivePolicy {
    std::map<std::string_view, std::size_t> ranks;
    std::optional<ViewTime> floor, ceiling;
    std::uint64_t tolerance = 0;

    std::size_t rank(std::string_view origin) const
    {
        const auto entry = ranks.find(origin);
        return entry == ranks.end() ? ranks.size() : entry->second;
    }

    bool usable(ViewTime time) const
    {
        return time.nonnegative && time.order != 0 && (!floor || time >= *floor) && (!ceiling || time <= *ceiling);
    }
};

ActivePolicy readActivePolicy(const Value &value)
{
    checkFields(value, "policy|origins|min_at|max_at|tolerance_ms", selectionRule);
    requireRule(text(member(value, "policy")) == "rating-active/1", selectionRule);
    ActivePolicy policy;
    if (const auto *origins = member(value, "origins")) {
        for (const auto id : originList(origins, selectionRule))
            requireRule(policy.ranks.emplace(id, policy.ranks.size()).second, selectionRule);
    }
    const auto readBound = [](const Value *bound) {
        requireRule(get<std::uint64_t>(bound) || get<Negative>(bound), selectionRule);
        return ViewTime::read(bound);
    };
    if (const auto *floor = member(value, "min_at"))
        policy.floor = readBound(floor);
    if (const auto *ceiling = member(value, "max_at"))
        policy.ceiling = readBound(ceiling);
    requireRule(!policy.floor || !policy.ceiling || *policy.floor <= *policy.ceiling, selectionRule);
    if (const auto *tolerance = member(value, "tolerance_ms")) {
        const auto *ms = get<std::uint64_t>(tolerance);
        requireRule(ms, selectionRule);
        policy.tolerance = *ms;
    }
    return policy;
}

enum class ViewName { Diagnostics, Heads, Canonical, Annotation, Preference, Citation, Sources, SimilarCovers };

struct ViewRequest {
    ViewName name;
    ViewTrust trust;
    std::string_view listener, subject, kind;
    AssertionKey key{};
    std::optional<ActivePolicy> selection;
};

ViewRequest readViewRequest(const Value &body)
{
    const auto name = requireText(member(body, "view"));
    static constexpr std::pair<std::string_view, ViewName> names[] = {
        {"diagnostics", ViewName::Diagnostics}, {"heads", ViewName::Heads}, {"canonical", ViewName::Canonical},
        {"annotation", ViewName::Annotation}, {"preference", ViewName::Preference}, {"citation", ViewName::Citation},
        {"sources", ViewName::Sources}, {"similar-covers", ViewName::SimilarCovers},
    };
    const auto found = std::ranges::find(names, name, [](const auto &entry) { return entry.first; });
    requireRule(found != std::end(names), "VIEW-UNKNOWN");
    ViewRequest result{};
    result.name = found->second;
    result.trust = readTrust(member(body, "trust"));
    switch (result.name) {
    case ViewName::Diagnostics:
        checkFields(body, "view", requestRule);
        break;
    case ViewName::Heads: {
        checkFields(body, "view|trust|record|key", requestRule);
        const auto record = text(member(body, "record"));
        const auto *key = get<Value::Array>(member(body, "key"));
        requireRule(oneOf(record, "annotation|link") && key && key->size() == 3, requestRule);
        if (record == "annotation")
            result.key = {Annotation, {requireId(&(*key)[0], "listener"), requireId(&(*key)[1]), requireText(&(*key)[2])}};
        else
            result.key = {Link, {requireId(&(*key)[0]), requireText(&(*key)[1]), requireText(&(*key)[2])}};
        break;
    }
    case ViewName::Annotation:
    case ViewName::Preference: {
        const bool preference = result.name == ViewName::Preference;
        checkFields(body, preference ? "view|trust|listener|subject" : "view|trust|listener|subject|kind|selection",
            requestRule);
        result.listener = requireId(member(body, "listener"), "listener");
        result.subject = requireId(member(body, "subject"));
        result.kind = preference ? "preference/1" : requireText(member(body, "kind"));
        if (const auto *selection = member(body, "selection")) {
            requireRule(result.kind == "rating/1", selectionRule);
            result.selection = readActivePolicy(*selection);
        }
        break;
    }
    case ViewName::Citation:
        checkFields(body, "view|trust|revision", requestRule);
        result.subject = requireId(member(body, "revision"));
        break;
    case ViewName::Sources:
        checkFields(body, "view|trust|recording", requestRule);
        result.subject = requireId(member(body, "recording"), "recording");
        break;
    case ViewName::Canonical:
    case ViewName::SimilarCovers:
        checkFields(body, "view|trust|subject", requestRule);
        result.subject = requireId(member(body, "subject"), result.name == ViewName::SimilarCovers ? "artwork" : "");
        break;
    }
    return result;
}

class ViewOutput {
public:
    ViewOutput(std::ostream &stream, TransformContext &owner) : json(stream), context(owner) {}

    void literal(std::string_view value)
    {
        if (!value.empty())
            json.write(value.data(), static_cast<std::streamsize>(value.size()));
    }

    void value(const Value *data, unsigned depth)
    {
        if (!data) {
            literal("null");
            return;
        }
        literal(dumpTwinValue(*data, &context.memory, depth));
    }

    void text(std::string_view name)
    {
        const auto data = stringValue(name);
        value(&data, 0);
    }

    void ids(const auto &ids)
    {
        array(ids, [&](auto id) { text(id); });
    }

    void array(const auto &entries, const auto &element)
    {
        literal("[");
        std::string_view separator;
        for (const auto &entry : entries) {
            literal(separator);
            element(entry);
            separator = ",";
        }
        literal("]");
    }

private:
    std::ostream &json;
    TransformContext &context;
};

void outputHeads(ViewOutput &out, const AdapterViewGraph &graph, const auto &revisions)
{
    out.array(revisions, [&](auto index) { out.text(graph.revision(index).id); });
}

void outputAnnotationValue(ViewOutput &out, ViewHoldings &holdings, const ViewRevision *entry,
    unsigned depth, bool maskWithheld = false)
{
    if (!entry || entry->state != "set" || (maskWithheld && entry->withheld)) {
        out.value(nullptr, depth);
        return;
    }
    const auto held = holdings.find(entry->id);
    requireRule(held && held->first == Annotation && member(held->second, "value"), "ADAPTER-STATE");
    out.value(member(held->second, "value"), depth);
}

void outputActive(ViewOutput &out, const AdapterViewGraph &graph, ViewRevisions &remaining,
    const ActivePolicy &policy)
{
    const auto emit = [&](const ViewRevision *winner, std::string_view reason) {
        out.literal("{\"state\":");
        out.text(!winner ? "none" : winner->score ? "set" : winner->withheld ? "withheld" : "cleared");
        out.literal(",\"value\":");
        if (winner && winner->score) {
            const Value score{*winner->score};
            out.value(&score, 2);
        } else {
            out.value(nullptr, 2);
        }
        out.literal(",\"revision\":");
        if (winner)
            out.text(winner->id);
        else
            out.value(nullptr, 2);
        out.literal(",\"decided_by\":");
        out.text(reason);
        out.literal("}");
    };
    if (remaining.empty())
        return emit(nullptr, "none");
    const auto latest = [&](auto first, auto last) {
        return *std::max_element(first, last, [&](auto a, auto b) { return graph.less(a, b); });
    };
    if (remaining.size() == 1)
        return emit(&graph.revision(remaining.front()), "causal");

    const auto rank = [&](auto i) { return policy.rank(graph.revision(i).origin); };
    if (!policy.ranks.empty()) {
        const auto bestRank = rank(*std::ranges::min_element(remaining, {}, rank));
        std::erase_if(remaining, [&](auto i) { return rank(i) != bestRank; });
        if (remaining.size() == 1)
            return emit(&graph.revision(remaining.front()), "origin-preference");
    }
    const auto at = [&](auto i) { return graph.revision(i).at; };
    if (std::ranges::all_of(remaining, [&](auto i) { return policy.usable(at(i)); })) {
        const auto lastAt = at(latest(remaining.begin(), remaining.end())).order;
        std::erase_if(remaining, [&](auto i) { return lastAt - at(i).order > policy.tolerance; });
        if (remaining.size() == 1)
            return emit(&graph.revision(remaining.front()), "time");
    }
    const auto score = [&](auto i) { return graph.revision(i).score; };
    const auto highest = score(*std::ranges::max_element(remaining, {}, score));
    if (!highest)
        return emit(&graph.revision(latest(remaining.begin(), remaining.end())), "all-cleared");
    const auto numeric = std::ranges::count_if(remaining, [&](auto i) { return score(i).has_value(); });
    std::erase_if(remaining, [&](auto i) { return score(i) != highest; });
    return emit(&graph.revision(latest(remaining.begin(), remaining.end())),
        remaining.size() > 1 ? "id" : numeric > 1 ? "highest" : "number-over-clear");
}

void outputAnnotation(ViewOutput &out, AdapterViewGraph &graph, ViewHoldings &holdings,
    const ViewRequest &query, TransformContext &context)
{
    const auto &listeners = graph.aliases("same-listener");
    const auto &aliases = graph.subjectAliases(query.subject);
    auto subjects = aliases.component(query.subject);
    if (subjects.empty())
        subjects = std::span(&query.subject, 1);
    ViewRevisions revisions(&context.memory), heads(&context.memory), foreign(&context.memory);
    for (const auto subject : subjects) {
        const auto [first, last] = graph.annotations(subject, query.kind);
        for (const auto &[entry, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            const auto keyedHeads = graph.heads(*key);
            if (listeners.canon(query.listener) == listeners.canon(key->fields[0])) {
                heads.append_range(keyedHeads);
                for (const auto i : graph.keyedRevisions(*key)) {
                    if (query.trust.admits(graph.revision(i).origin))
                        revisions.push_back(i);
                }
            } else {
                foreign.append_range(keyedHeads);
            }
        }
    }
    const auto order = [&](auto a, auto b) { return graph.less(a, b); };
    std::ranges::sort(heads, order);
    std::ranges::sort(foreign, [&](auto a, auto b) {
        const auto &x = graph.revision(a), &y = graph.revision(b);
        return std::tie(x.key.fields[0], x.at, x.id) < std::tie(y.key.fields[0], y.at, y.id);
    });
    const auto logical = graph.logicalHeads(revisions, heads);
    ViewRevisions representatives(&context.memory);
    for (const auto &group : logical)
        representatives.push_back(graph.representative(group));
    const auto *winner = representatives.empty() ? nullptr
        : &graph.revision(*std::ranges::max_element(representatives, order));
    const bool preference = query.name == ViewName::Preference;
    out.literal("{\"heads\":");
    outputHeads(out, graph, heads);
    out.literal(",\"logical\":");
    out.array(logical, [&](const auto &group) { outputHeads(out, graph, group); });
    out.literal(",\"current\":");
    outputAnnotationValue(out, holdings, winner, 1, preference);
    out.literal(logical.size() > 1 ? ",\"conflict\":true,\"foreign\":" : ",\"conflict\":false,\"foreign\":");
    out.array(foreign, [&](auto i) {
        const auto &head = graph.revision(i);
        out.literal("{\"listener\":");
        out.text(head.key.fields[0]);
        out.literal(",\"head\":");
        out.text(head.id);
        out.literal(",\"value\":");
        outputAnnotationValue(out, holdings, &head, 3);
        out.literal("}");
    });
    if (preference) {
        out.literal(",\"state\":");
        out.text(!winner ? "unobserved" : winner->withheld ? "withheld" : winner->state);
    }
    if (query.selection) {
        out.literal(",\"active\":");
        outputActive(out, graph, representatives, *query.selection);
    }
    out.literal("}");
}

void outputCanonical(ViewOutput &out, AdapterViewGraph &graph, std::string_view subject,
    TransformContext &context)
{
    const auto relation = subjectAliasRelation(subject);
    const auto &aliases = graph.aliases(relation);
    auto members = aliases.component(subject);
    if (members.empty())
        members = std::span(&subject, 1);
    const auto scope = aliases.beforeDissolution(subject);
    std::pmr::vector<std::pair<const AssertionKey *, std::string_view>> inert(&context.memory);
    if (!scope.empty()) {
        const auto [first, last] = graph.links(relation);
        for (const auto &[name, key] : std::ranges::subrange(first, last)) {
            context.checkpoint();
            if (!std::ranges::binary_search(scope, key->fields[0]) && !std::ranges::binary_search(scope, key->fields[2]))
                continue;
            if (const auto reason = graph.inertReason(*key); !reason.empty())
                inert.emplace_back(key, reason);
        }
    }
    out.literal("{\"canonical\":");
    out.text(aliases.canon(subject));
    out.literal(",\"members\":");
    out.ids(members);
    out.literal(",\"inert\":");
    out.array(inert, [&](const auto &entry) {
        out.literal("{\"key\":");
        out.ids(entry.first->fields);
        out.literal(",\"reason\":");
        out.text(entry.second);
        out.literal("}");
    });
    out.literal("}");
}

void outputSources(ViewOutput &out, AdapterViewGraph &graph, std::string_view recording,
    TransformContext &context)
{
    const auto &aliases = graph.aliases("same-as");
    const auto wanted = aliases.canon(recording);
    std::pmr::set<std::string_view> targets({wanted}, &context.memory), sources(&context.memory);
    const auto [first, last] = graph.links("plays-recording");
    for (const auto &[name, key] : std::ranges::subrange(first, last)) {
        context.checkpoint();
        if (aliases.canon(key->fields[2]) == wanted && graph.linkEffective(*key))
            targets.emplace(aliases.canon(key->fields[0]));
    }
    for (const auto relation : {"listing-of", "file-of"}) {
        const auto [begin, end] = graph.links(relation);
        for (const auto &[name, key] : std::ranges::subrange(begin, end)) {
            context.checkpoint();
            if (targets.contains(aliases.canon(key->fields[2])) && graph.linkEffective(*key))
                sources.emplace(key->fields[0]);
        }
    }
    out.literal("{\"sources\":");
    out.ids(sources);
    out.literal("}");
}

void outputCovers(ViewOutput &out, AdapterViewGraph &graph, std::string_view subject, TransformContext &context)
{
    std::pmr::set<std::string_view> neighbours(&context.memory);
    const auto [first, last] = graph.links("similar-cover");
    for (const auto &[name, key] : std::ranges::subrange(first, last)) {
        context.checkpoint();
        const auto [a, relation, b] = key->fields;
        if ((a == subject || b == subject) && graph.linkEffective(*key))
            neighbours.emplace(a == subject ? b : a);
    }
    out.literal("{\"artworks\":");
    out.ids(neighbours);
    out.literal("}");
}

void outputCitation(ViewOutput &out, AdapterViewGraph &graph, ViewHoldings &holdings,
    const Value &body, TransformContext &context)
{
    const auto &cites = items(member(body, "cites"));
    const auto edit = textMember(body, "edit");
    const bool expand = graph.coherentEdit(edit);
    std::pmr::set<std::pmr::string, std::less<>> evaluated(&context.memory);
    ViewIds missing(&context.memory), ineffective(&context.memory);
    const auto evaluate = [&](std::string_view id, const auto &target) {
        const auto [entry, inserted] = evaluated.emplace(id);
        if (!inserted)
            return;
        if (!target || (target->first != Annotation && target->first != Link && target->first != Evidence))
            missing.push_back(*entry);
        else if (target->first == Link && !graph.linkEffective(concreteAssertionKey(Link, target->second)))
            ineffective.push_back(*entry);
    };
    for (const auto &citation : cites) {
        const auto id = asText(citation);
        const auto target = holdings.find(id);
        if (expand && target && target->first == Annotation && textMember(target->second, "edit") == edit) {
            for (const auto &basis : items(member(target->second, "cites"))) {
                const auto ref = asText(basis);
                if (!evaluated.contains(ref))
                    evaluate(ref, holdings.find(ref));
            }
        } else {
            evaluate(id, target);
        }
    }
    std::ranges::sort(missing);
    std::ranges::sort(ineffective);
    out.literal("{\"state\":");
    out.text(cites.empty() ? "no-declared-basis" : missing.empty() ? "verifiable" : "unverifiable");
    out.literal(",\"missing\":");
    out.ids(missing);
    out.literal(",\"ineffective\":");
    out.ids(ineffective);
    out.literal("}");
}

void runView(const ViewRequest &query, ViewHoldings &holdings, ViewOutput &out, TransformContext &context)
{
    AdapterViewGraph graph(holdings, context, query.trust);
    if (query.name == ViewName::Heads) {
        graph.loadAssertions(query.key.record, &query.key);
        graph.resolve();
        auto keyedHeads = graph.heads(query.key);
        ViewIds ids(&context.memory);
        for (const auto i : keyedHeads)
            ids.push_back(graph.revision(i).id);
        std::ranges::sort(ids);
        out.literal("{\"heads\":");
        out.ids(ids);
        out.literal("}");
        return;
    }

    const auto cited = query.name == ViewName::Citation ? holdings.find(query.subject) : std::nullopt;
    requireRule(query.name != ViewName::Citation || cited, "VIEW-UNHELD");
    if (query.name != ViewName::Citation || !items(member(cited->second, "cites")).empty())
        graph.loadAssertions(Link);
    if (query.name == ViewName::Diagnostics || query.name == ViewName::Annotation || query.name == ViewName::Preference
        || (cited && cited->first == Annotation && !textMember(cited->second, "edit").empty()))
        graph.loadAssertions(Annotation);
    graph.resolve(query.name == ViewName::Diagnostics);
    switch (query.name) {
    case ViewName::Diagnostics:
        out.literal("{\"diagnostics\":");
        out.array(graph.diagnostics(), [&](const ViewDiagnostic &row) {
            out.literal("{\"rule\":");
            out.text(row.rule);
            out.literal(",\"id\":");
            out.text(row.id);
            out.literal(",\"parent\":");
            out.text(row.parent);
            out.literal("}");
        });
        out.literal("}");
        break;
    case ViewName::Canonical: outputCanonical(out, graph, query.subject, context); break;
    case ViewName::Annotation:
    case ViewName::Preference: outputAnnotation(out, graph, holdings, query, context); break;
    case ViewName::Citation: outputCitation(out, graph, holdings, cited->second, context); break;
    case ViewName::Sources: outputSources(out, graph, query.subject, context); break;
    case ViewName::SimilarCovers: outputCovers(out, graph, query.subject, context); break;
    case ViewName::Heads: break;
    }
}

}

void queryAdapterView(const std::filesystem::path &state, const Value &request, std::ostream &output,
    const AdapterOptions &options)
try {
    const auto query = readViewRequest(request);
    auto settings = options.io;
    constexpr auto responseLimit = std::uint64_t{16} << 20;
    settings.limits.stageBytes = std::min(settings.limits.stageBytes, responseLimit);
    settings.limits.outputBytes = std::min(settings.limits.outputBytes, responseLimit);
    TransformContext context(settings);
    OutputStage staged({}, context);
    {
        AdapterDatabase db(state, settings.cancelled);
        AdapterTransaction transaction(db);
        ViewHoldings holdings(db, context);
        ViewOutput json(staged.output(), context);
        runView(query, holdings, json, context);
        json.literal("\n");
        transaction.commit();
    }
    staged.publish(&output);
} catch (const std::system_error &) {
    throw CodecError("ADAPTER-IO");
}

}
