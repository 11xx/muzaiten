#include "view_caller.h"

#include "domain/CoreStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/Twin.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <ranges>
#include <stdexcept>

#include <sqlite3.h>

namespace {
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

struct QueryWork {
    std::size_t statements = 0, scanSteps = 0, vmSteps = 0;
};

QueryWork work;

int trackQueryWork(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, [](unsigned, void *, void *raw, void *) {
        auto *statement = static_cast<sqlite3_stmt *>(raw);
        ++work.statements;
        work.scanSteps += static_cast<std::size_t>(sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1));
        work.vmSteps += static_cast<std::size_t>(sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_VM_STEP, 1));
        return 0;
    }, nullptr);
}

template<class T>
T getResult(CoreResult<T> value)
{
    if (!value) throw value.error();
    return std::move(*value);
}

Value str(std::string_view value) { return {std::string(value)}; }
Value optionalString(const std::optional<std::string> &value) { return value ? str(*value) : Value{}; }

class Object {
public:
    Object &put(std::string_view name, Value value)
    {
        fields.emplace_back(str(name), std::move(value));
        return *this;
    }
    Value take() { return {std::move(fields)}; }

private:
    Value::Map fields;
};

Value array(const auto &values, const auto &convert)
{
    Value::Array result;
    for (const auto &value : values) result.push_back(convert(value));
    return {std::move(result)};
}

Value ids(const std::vector<std::string> &values) { return array(values, str); }

std::string_view name(PersonalState state)
{
    constexpr std::string_view names[]{"unobserved", "set", "cleared", "erased", "withheld"};
    return names[static_cast<unsigned>(state)];
}

std::string_view name(LinkState state)
{
    constexpr std::string_view names[]{"inactive", "candidate", "rejected", "accepted", "conflicted"};
    return names[static_cast<unsigned>(state)];
}

Value copy(const Value &value) { return decodeRecord(encodeRecord(value)); }

Value annotationValue(const AnnotationHead *head, bool preference = false)
{
    if (head && head->value && (!preference || head->state != PersonalState::Withheld))
        return copy(*head->value);
    return {};
}

const AnnotationHead *winner(const AnnotationView &view)
{
    if (!view.current) return nullptr;
    const auto found = std::ranges::find(view.heads, *view.current, &AnnotationHead::id);
    if (found == view.heads.end()) throw std::logic_error("Selected an absent head");
    return &*found;
}

Value headDetails(const AnnotationHead &head)
{
    return Object{}.put("id", str(head.id)).put("listener", str(head.key.listener)).put("subject", str(head.key.subject))
        .put("kind", str(head.key.kind)).put("origin", str(head.origin)).put("edit", optionalString(head.edit))
        .put("state", str(name(head.state))).put("at", head.at.nonnegative ? Value{head.at.order} : Value{Negative{~head.at.order}})
        .put("value", annotationValue(&head)).take();
}

Object group(const AnnotationView &view, bool preference, bool details)
{
    Object result;
    result.put("heads", array(view.heads, [](const auto &head) { return str(head.id); }))
        .put("logical", array(view.logical, [](const auto &logical) { return ids(logical.heads); }))
        .put("conflict", Value{view.conflict()})
        .put("foreign", array(view.foreign, [&](const auto &row) {
            auto item = Object{}.put("listener", str(row.head.key.listener)).put("head", str(row.head.id))
                .put("value", annotationValue(&row.head)).take();
            if (!details) return item;
            return Object{}.put("view", std::move(item)).put("canonical", str(row.canonicalListener))
                .put("revision", headDetails(row.head)).take();
        }));
    if (!preference) result.put("current", annotationValue(winner(view)));
    if (details) {
        result.put("canonical_subject", str(view.canonicalSubject))
            .put("canonical_listener", str(view.canonicalListener)).put("selected", optionalString(view.current))
            .put("revisions", array(view.heads, headDetails))
            .put("logically_retired", ids(view.logicallyRetired)).put("incoherent_edits", ids(view.incoherentEdits))
            .put("representatives", array(view.logical, [](const auto &logical) { return str(logical.representative); }));
    }
    return result;
}

Value rating(const ActiveRating &active, bool details)
{
    constexpr std::string_view reasons[]{"none", "causal", "origin-preference", "time", "all-cleared",
        "number-over-clear", "highest", "id"};
    const auto state = !active.revision ? "none"
        : !details && active.state == PersonalState::Erased ? "cleared" : name(active.state);
    return Object{}.put("state", str(state)).put("value", active.score ? Value{std::uint64_t(*active.score)} : Value{})
        .put("revision", optionalString(active.revision)).put("decided_by", str(reasons[static_cast<unsigned>(active.reason)]))
        .take();
}

Value preference(const PreferenceView &view, bool details)
{
    auto output = group(view.group, true, details);
    auto typed = view.value ? str(*view.value == Preference::Like ? "like" : "dislike") : Value{};
    return output.put("current", std::move(typed)).put("state", str(name(view.state))).take();
}

Value keyGroups(const std::vector<IdentifierKey> &keys)
{
    Object grouped;
    for (const auto subrange : keys | std::views::chunk_by([](const auto &a, const auto &b) {
        return a.nameSpace == b.nameSpace;
    })) {
        Object byName;
        for (const auto &key : subrange) byName.put(key.key, ids(key.ids));
        grouped.put(subrange.front().nameSpace, byName.take());
    }
    return grouped.take();
}

Value identifiers(const SubjectIdentifiers &view)
{
    return Object{}.put("canonical", str(view.canonical)).put("accepted", keyGroups(view.accepted))
        .put("candidates", keyGroups(view.candidates)).put("stated", keyGroups(view.stated)).take();
}

Value lookup(const IdentifierLookup &view, bool details)
{
    constexpr std::string_view states[]{"unmatched", "unique", "ambiguous"};
    return Object{}.put("identifier", str(view.identifier)).put("state", str(states[static_cast<unsigned>(view.state)]))
        .put("matches", array(view.matches, [&](const auto &match) {
            auto item = Object{}.put("canonical", str(match.canonical)).put("subjects", ids(match.subjects))
                .put("links", ids(match.links)).take();
            if (!details) return item;
            return Object{}.put("match", std::move(item)).put("verified", Value{match.verified}).take();
        }))
        .put("candidates", array(view.candidates, [](const auto &candidate) {
            return Object{}.put("subject", str(candidate.subject)).put("state", str(name(candidate.state)))
                .put("links", ids(candidate.links)).take();
        })).put("resolutions", ids(view.resolutions)).put("stated", ids(view.stated)).take();
}

Value preferred(const PreferredIdentifier &view, bool details)
{
    constexpr std::string_view states[]{"assigned", "preferred", "ambiguous"};
    auto item = Object{}.put("canonical", str(view.canonical)).put("state", str(states[static_cast<unsigned>(view.state)]))
        .put("identifier", optionalString(view.identifier)).put("handle", str(view.handle))
        .put("candidates", ids(view.candidates)).put("links", ids(view.links)).put("resolutions", ids(view.resolutions)).take();
    if (!details) return item;
    return Object{}.put("preferred", std::move(item)).put("verified", Value{view.verified}).take();
}

Value descriptor(const MetadataSource &source)
{
    return std::visit([](const auto &value) {
        using Source = std::decay_t<decltype(value)>;
        Object result;
        if constexpr (std::is_same_v<Source, CatalogueMetadataSource>) {
            result.put("service", str(value.service)).put("key", str(value.key));
            if (!value.item.empty()) result.put("item", str(value.item));
        } else if constexpr (std::is_same_v<Source, FileMetadataSource>) {
            result.put("file", str(value.id));
        } else if constexpr (std::is_same_v<Source, ListingMetadataSource>) {
            result.put("listing", str(value.id));
        } else {
            result.put("key", str(value.key));
        }
        return result.take();
    }, source);
}

Value metadata(const MetadataView &view, bool details)
{
    Object fields, basis, conflicts;
    for (const auto &field : view.fields) {
        fields.put(field.name, copy(field.value));
        basis.put(field.name, Object{}.put("kind", str(field.basis == MetadataBasis::Observation ? "observation" : "entity"))
            .put("id", str(field.id)).take());
        if (!field.conflicts.empty()) conflicts.put(field.name, ids(field.conflicts));
    }
    auto observations = array(view.observations, [&](const auto &obs) {
        if (!details) return str(obs.id);
        Object observed;
        for (const auto &field : obs.fields) observed.put(field.name, copy(field.value));
        return Object{}.put("id", str(obs.id)).put("subject", str(obs.subject))
            .put("source", descriptor(obs.source)).put("supplier", optionalString(obs.supplier))
            .put("origin", optionalString(obs.origin)).put("fields", observed.take()).take();
    });
    return Object{}.put("canonical", str(view.canonical)).put("fields", fields.take())
        .put("basis", basis.take()).put("conflicts", conflicts.take()).put("observations", std::move(observations)).take();
}

Value sources(const std::vector<RecordingSource> &view, bool details)
{
    return Object{}.put("sources", array(view, [&](const auto &source) {
        if (!details) return str(source.id);
        return Object{}.put("id", str(source.id)).put("kind", str(source.kind == RecordingSourceKind::File ? "file" : "listing"))
            .put("private", Value{source.privateSource}).put("bindings", array(source.bindings, [](const auto &binding) {
                return Object{}.put("target", str(binding.target)).put("links", ids(binding.links))
                    .put("plays", ids(binding.playsRecording)).take();
            })).take();
    })).take();
}

std::vector<std::string> textArray(const Value *list)
{
    std::vector<std::string> result;
    for (const auto &item : items(list)) result.emplace_back(asText(item));
    return result;
}

std::vector<MetadataSource> priorities(const Value &request)
{
    std::vector<MetadataSource> result;
    for (const auto &source : items(member(request, "sources"))) {
        if (member(source, "service")) result.emplace_back(CatalogueMetadataSource{
            std::string(textMember(source, "service")), std::string(textMember(source, "item")),
            std::string(textMember(source, "key"))});
        else if (member(source, "file")) result.emplace_back(FileMetadataSource{std::string(textMember(source, "file"))});
        else if (member(source, "listing")) result.emplace_back(ListingMetadataSource{std::string(textMember(source, "listing"))});
        else result.emplace_back(PrivateMetadataSource{std::string(textMember(source, "key"))});
    }
    return result;
}

Value runRequest(CoreStore &store, const Value &query, const std::function<bool()> &cancelled)
{
    const auto *trust = member(query, "trust");
    const auto origins = textArray(member(trust, "origins"));
    const CoreViewOptions options{{!trust ? AssertionTrust::Scope::Installation
        : member(trust, "all") ? AssertionTrust::Scope::All : AssertionTrust::Scope::Selected, origins}, cancelled};
    const auto *selection = member(query, "selection");
    const auto orderedOrigins = textArray(member(selection, "origins"));
    const auto bound = [&](std::string_view field) -> std::optional<ViewTime> {
        const auto *value = member(selection, field);
        return value ? std::optional(ViewTime::read(value)) : std::nullopt;
    };
    const auto *tolerance = get<std::uint64_t>(member(selection, "tolerance_ms"));
    const ActiveRatingPolicy policy{orderedOrigins, bound("min_at"), bound("max_at"), tolerance ? *tolerance : 0};
    const auto listener = textMember(query, "listener");
    const auto subject = textMember(query, "subject");
    const auto operation = textMember(query, "view");
    const auto *detailFlag = get<bool>(member(query, "details"));
    const bool details = detailFlag && *detailFlag;

    if (operation == "annotation" && !selection)
        return group(getResult(store.groupedAnnotations(listener, subject, textMember(query, "kind"), options)), false, details).take();
    if (operation == "preference")
        return preference(getResult(store.preferenceView(listener, subject, options)), details);
    if (operation == "annotation" || operation == "personal-page") {
        auto requested = textArray(member(query, "subjects"));
        if (operation != "personal-page") requested.emplace_back(subject);
        const auto results = getResult(store.personalViews(listener, requested, policy, options));
        if (operation == "personal-page") return array(results, [&](const auto &row) {
            return Object{}.put("subject", str(row.subject)).put("rating", rating(row.active, details))
                .put("preference", preference(row.preference, details)).take();
        });
        const auto &result = results.front();
        return group(result.ratings, false, details).put("active", rating(result.active, details)).take();
    }
    if (operation == "citation") {
        const auto status = getResult(store.citationBasis(textMember(query, "revision"), options));
        constexpr std::string_view states[]{"no-declared-basis", "verifiable", "unverifiable"};
        return Object{}.put("state", str(states[static_cast<unsigned>(status.status)])).put("missing", ids(status.missing))
            .put("ineffective", array(status.ineffective, [&](const auto &entry) {
                constexpr std::string_view reasons[]{"negative", "conflicted", "contradicted", "no-canonical"};
                if (!details) return str(entry.id);
                return Object{}.put("id", str(entry.id)).put("state", str(name(entry.state)))
                    .put("inert", entry.inert ? str(reasons[static_cast<unsigned>(*entry.inert)]) : Value{}).take();
            })).take();
    }
    if (operation == "identifier-lookup")
        return lookup(getResult(store.identifierLookup(textMember(query, "identifier"), options)), details);
    if (operation == "preferred-identifier")
        return preferred(getResult(store.preferredIdentifier(subject, textArray(member(query, "namespaces")),
            textArray(member(query, "prefer")), options)), details);
    if (operation == "identifiers")
        return identifiers(getResult(store.subjectIdentifiers(subject, options)));
    if (operation == "metadata")
        return metadata(getResult(store.metadataView(subject, priorities(query), options)), details);
    if (operation == "sources")
        return sources(getResult(store.recordingSources(textMember(query, "recording"), options)), details);
    if (operation == "similar-covers")
        return Object{}.put("artworks", ids(getResult(store.similarCovers(subject, options)))).take();
    if (operation == "catalogue-page") {
        const auto request = textArray(member(query, "subjects"));
        return array(getResult(store.catalogueViews(request, priorities(query), options)), [&](const auto &page) {
            return Object{}.put("subject", str(page.subject)).put("identifiers", identifiers(page.identifiers))
                .put("metadata", metadata(page.metadata, details)).put("sources", sources(page.sources, details)).take();
        });
    }
    if (operation == "exact") {
        const auto held = getResult(store.find(subject));
        return held ? Object{}.put("kind", str(held->kind)).put("body", decodeRecord(held->body)).take() : Value{};
    }
    throw std::runtime_error("Unknown Core test view");
}
}

void installViewBenchmark()
{
    sqlite3_auto_extension(reinterpret_cast<void (*)()>(trackQueryWork));
}

void runViewFixture(CoreStore &store, std::string_view operation)
{
    std::string line;
    if (!std::getline(std::cin, line)) throw std::runtime_error("Expected a test view request");
    const auto request = decodeRecord(buildTwinRecord(line + '\n'));
    const auto *steps = get<std::uint64_t>(member(request, "steps"));
    std::size_t checkpoints = 0;
    const auto cancelled = [&] {
        if (!steps || ++checkpoints != *steps) return false;
        if (operation == "writer-view-stall" || operation == "view-stall") {
            std::cout << "pinned" << std::endl;
            std::string resume;
            if (!std::getline(std::cin, resume)) throw std::runtime_error("Missing snapshot continuation");
        }
        return operation == "view-cancel";
    };
    const auto *iterations = get<std::uint64_t>(member(request, "iterations"));
    const auto reopen = work;
    if (operation == "view-bench") work = {};
    const auto start = std::chrono::steady_clock::now();
    auto output = runRequest(store, request, cancelled);
    const auto first = std::chrono::steady_clock::now();
    const auto micros = [](auto duration) {
        return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    };
    if (iterations) {
        for (std::uint64_t i = 1; i < *iterations; ++i) output = runRequest(store, request, {});
        const auto done = std::chrono::steady_clock::now();
        std::cerr << "query_us " << micros(done - start) << '\n';
        std::cerr << "first_us " << micros(first - start)
            << " warm_us " << (*iterations > 1 ? micros(done - first) : 0) << ' ';
    }
    if (operation == "view-bench") {
        std::cerr << "open_statements " << reopen.statements << " open_scan_steps " << reopen.scanSteps
            << " open_vm_steps " << reopen.vmSteps << " statements " << work.statements
            << " scan_steps " << work.scanSteps << " vm_steps " << work.vmSteps << '\n';
    }
    std::cout << dumpTwinValue(output, std::pmr::get_default_resource(), 0) << '\n';
}
