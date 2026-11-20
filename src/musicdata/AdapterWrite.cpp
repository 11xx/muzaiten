#include "AdapterStore.h"

#include "AdapterIndex.h"
#include "AdapterViewInternal.h"

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
constexpr auto writeRule = "WRITE-REQUEST";
constexpr auto reuseRule = "WRITE-EDIT-REUSED";
constexpr auto actFields = std::array{"origin", "at", "kind", "state", "value"};

void checkAnnotation(const Value &body, ValueProfile profile)
{
    checkRecordShape(Annotation, body, Carrier::Mhm, profile);
    checkSemanticRecord(Annotation, body);
}

void checkHeldSubject(ViewHoldings &holdings, std::string_view subject)
{
    requireRule(prefix(subject) == "ext" || !holdings.isHeldExtension(subject), "ID-KIND");
}

bool inGroup(const AssertionKey &key, const ViewAliases &listeners, const ViewAliases &subjects,
    std::string_view listener, std::string_view subject)
{
    return listeners.canon(key.fields[0]) == listener && subjects.canon(key.fields[1]) == subject;
}

void outputRevision(ViewOutput &out, const Value &body, TransformContext &context)
{
    out.literal("{");
    std::string_view separator;
    for (const auto field : {"id", "listener", "subject", "kind", "state", "supersedes", "edit", "cites"}) {
        const auto *value = member(body, field);
        if (!value)
            continue;
        out.literal(separator);
        separator = ",";
        out.text(field);
        out.literal(":");
        if (const auto *list = get<Value::Array>(value)) {
            ViewIds ids(&context.memory);
            for (const auto &entry : *list)
                ids.push_back(asText(entry));
            std::ranges::sort(ids);
            out.ids(ids);
        } else {
            out.value(value, 0);
        }
    }
    out.literal("}");
}

void replay(ViewHoldings &holdings, AdapterViewGraph &graph, ViewRevisions &prior, const Value &request,
    const ViewAliases &listeners, const ViewAliases &subjects, ViewOutput &out, TransformContext &context)
{
    const auto listener = listeners.canon(textMember(request, "listener"));
    const auto subject = subjects.canon(textMember(request, "subject"));
    std::ranges::sort(prior, {}, [&](auto index) { return graph.revision(index).key; });
    std::array<std::optional<Bytes>, actFields.size()> expected;
    for (std::size_t i = 0; i < actFields.size(); ++i) {
        if (const auto *value = member(request, actFields[i]))
            expected[i] = encodeRecord(*value);
    }
    bool reached = false;
    const AssertionKey *previous = nullptr;
    out.array(prior, [&](auto index) {
        const auto &revision = graph.revision(index);
        requireRule(!previous || *previous != revision.key, reuseRule);
        previous = &revision.key;
        const auto held = holdings.find(revision.id);
        requireRule(held && held->first == Annotation && textMember(held->second, "id") == revision.id, "ADAPTER-STATE");
        const auto &body = held->second;
        if (revision.key.fields[1] != textMember(request, "subject"))
            checkHeldSubject(holdings, revision.key.fields[1]);
        checkAnnotation(body, context.options.reader.structure.profile);
        for (std::size_t i = 0; i < actFields.size(); ++i) {
            const auto *value = member(body, actFields[i]);
            requireRule(value ? expected[i] && encodeRecord(*value) == *expected[i] : !expected[i], reuseRule);
        }
        reached |= inGroup(revision.key, listeners, subjects, listener, subject);
        outputRevision(out, body, context);
    });
    requireRule(reached, reuseRule);
}

void citeGroups(AdapterViewGraph &graph, std::string_view relation, const ViewIdSet &roots,
    ViewIdSet &cites, TransformContext &context)
{
    const auto &aliases = graph.aliases(relation);
    const auto [first, last] = graph.links(relation);
    for (auto it = first; it != last; ++it) {
        context.checkpoint();
        const auto &key = *it->second;
        if (roots.contains(aliases.canon(key.fields[0])) && graph.linkEffective(key)) {
            for (const auto index : graph.heads(key))
                cites.emplace(graph.revision(index).id);
        }
    }
}

Value idArray(const auto &ids)
{
    Value::Array result;
    result.reserve(ids.size());
    for (const auto &id : ids)
        result.push_back(stringValue(id));
    return {std::move(result)};
}

void mint(AdapterDatabase &db, ViewHoldings &holdings, AdapterViewGraph &graph, Value &request,
    const ViewAliases &listeners, const ViewAliases &subjects, std::string_view edit, ViewOutput &out,
    TransformContext &context)
{
    const auto listener = textMember(request, "listener"), subject = textMember(request, "subject");
    const auto kind = textMember(request, "kind");
    const auto listenerRoot = listeners.canon(listener), subjectRoot = subjects.canon(subject);
    const auto members = viewMembers(subjects, subject);
    std::pmr::set<AssertionKey> keys(&context.memory);
    for (const auto id : members) {
        const auto [first, last] = graph.annotations(id, kind);
        for (auto it = first; it != last; ++it) {
            context.checkpoint();
            const auto &key = *it->second;
            if (inGroup(key, listeners, subjects, listenerRoot, subjectRoot) && !graph.heads(key).empty())
                keys.emplace(key);
        }
    }
    if (keys.empty()) {
        const auto acting = subject == subjectRoot || holdings.findEntity(subject, true) ? subject : subjectRoot;
        keys.insert({Annotation, {listener, acting, kind}});
    }

    ViewIdSet cites(&context.memory);
    const auto relation = subjectAliasRelation(subject);
    ViewIdSet listenerGroups({listenerRoot}, &context.memory);
    if (relation == "same-listener") {
        listenerGroups.emplace(subjectRoot);
    } else {
        const ViewIdSet subjectGroup({subjectRoot}, &context.memory);
        citeGroups(graph, relation, subjectGroup, cites, context);
    }
    if (relation == "same-listen") {
        for (const auto id : members) {
            context.checkpoint();
            if (const auto owner = graph.listenerOf(id); !owner.empty())
                listenerGroups.emplace(listeners.canon(owner));
        }
    }
    citeGroups(graph, "same-listener", listenerGroups, cites, context);

    const auto unavailable = graph.pendingAnnotationParents();
    std::pmr::vector<std::pmr::string> ids(&context.memory);
    ids.reserve(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        context.checkpoint();
        ids.emplace_back(TypeId::mint("annotation").format());
    }
    // All members share an act time, so ascending IDs also preserve the
    // concrete-key order when a view sorts equal-time revisions.
    std::ranges::sort(ids);
    requireRule(std::ranges::adjacent_find(ids) == ids.end(), "WRITE-ID-COLLISION");
    auto body = object();
    for (const auto field : {"origin", "kind", "state"})
        setMember(body, field, stringValue(textMember(request, field)));
    for (const auto field : {"at", "value"}) {
        if (auto *value = editMember(request, field))
            setMember(body, field, std::move(*value));
    }
    const auto profile = context.options.reader.structure.profile;
    if (const auto category = registeredValueClass(Annotation, textMember(body, "kind"), profile); !category.empty())
        setMember(body, "class", stringValue(category));
    setMember(body, "edit", stringValue(edit));

    upgradeHoldingIndex(db, context);
    HoldingIndex index(db);
    AdapterQuery collision(db, "SELECT id FROM identities WHERE id=?1 "
        "UNION ALL SELECT id FROM assertions WHERE id=?1 "
        "UNION ALL SELECT key FROM holdings WHERE key=?1 LIMIT 1");
    AdapterQuery identity(db, "INSERT INTO identities VALUES(?1,'annotation','',X'')");
    AdapterQuery assertion(db, "INSERT INTO assertions VALUES(?1,?2)");
    AdapterQuery holding(db, "INSERT INTO holdings VALUES(?1,?2)");
    std::size_t next = 0;
    out.array(keys, [&](const auto &key) {
        context.checkpoint();
        if (key.fields[1] != subject)
            checkHeldSubject(holdings, key.fields[1]);
        const std::string_view id = ids[next++];
        collision.bind(1, id);
        requireRule(!unavailable.contains(id) && !collision.next(), "WRITE-ID-COLLISION");
        collision.reset();
        ViewIds parents(&context.memory);
        for (const auto head : graph.heads(key))
            parents.push_back(graph.revision(head).id);
        std::ranges::sort(parents);
        setMember(body, "id", stringValue(id));
        setMember(body, "listener", stringValue(key.fields[0]));
        setMember(body, "subject", stringValue(key.fields[1]));
        setMember(body, "supersedes", idArray(parents));
        if (next > 1)
            setMember(body, "cites", idArray(std::span(ids).first(1)));
        else if (!cites.empty())
            setMember(body, "cites", idArray(cites));
        checkAnnotation(body, profile);
        const auto raw = encodeNamed(Annotation, body);
        requireRule(raw.size() <= maxFrameBytes, "RESOURCE-REFUSED");
        identity.bind(1, id);
        identity.write();
        assertion.bind(1, id);
        assertion.bind(2, raw);
        assertion.write();
        holding.bind(1, id);
        holding.bind(2, raw);
        holding.write();
        index.update(Annotation, raw, context);
        outputRevision(out, body, context);
    });
}

}

void writeAdapterAnnotation(const std::filesystem::path &state, Value request, std::ostream &output,
    const AdapterOptions &options)
try {
    checkFields(request, "listener|subject|kind|state|value|origin|at|trust|edit", writeRule);
    (void)requireId(member(request, "origin"), "origin", writeRule);
    (void)requireText(member(request, "kind"), writeRule);
    (void)requireText(member(request, "state"), writeRule);
    (void)requireId(member(request, "listener"), "listener", writeRule);
    const auto subject = requireId(member(request, "subject"), {}, writeRule);
    const auto *at = member(request, "at");
    requireRule(get<std::uint64_t>(at) || get<Negative>(at), writeRule);
    const auto *policy = member(request, "trust");
    requireRule(policy, "WRITE-TRUST");
    const auto trust = readTrust(policy, "WRITE-TRUST");
    const auto *supplied = member(request, "edit");
    const auto requestedEdit = supplied ? requireId(supplied, "edit", writeRule) : std::string_view{};

    auto settings = options.io;
    settings.limits.stageBytes = std::min({settings.limits.stageBytes, settings.limits.outputBytes, adapterResponseLimit});
    auto &decoded = settings.reader.structure.decodedBudget;
    decoded = std::min(decoded.value_or(options.decodedBytes), options.decodedBytes);
    TransformContext context(settings);
    OutputStage staged({}, context);
    {
        AdapterDatabase db(state, settings.cancelled);
        AdapterTransaction transaction(db, true);
        const auto edit = supplied ? std::string(requestedEdit) : TypeId::mint("edit").format();
        ViewHoldings holdings(db, context);
        checkHeldSubject(holdings, subject);
        AdapterViewGraph graph(holdings, context, trust);
        graph.loadAssertions(Link);
        graph.loadAssertions(Annotation);
        graph.resolve();
        const auto &listeners = graph.aliases("same-listener");
        const auto &subjects = graph.subjectAliases(subject);
        auto prior = graph.editRevisions(edit);
        ViewOutput out(staged.output(), context);
        out.literal("{\"edit\":");
        out.text(edit);
        out.literal(",\"minted\":");
        if (prior.empty()) {
            mint(db, holdings, graph, request, listeners, subjects, edit, out, context);
        } else {
            requireRule(supplied, "WRITE-ID-COLLISION");
            replay(holdings, graph, prior, request, listeners, subjects, out, context);
        }
        out.literal("}\n");
        // Seal the complete response while a staging failure can still roll back.
        (void)staged.rewind();
        transaction.commit();
    }
    try {
        staged.publish(&output);
    } catch (const CodecError &) {
        throw CodecError("WRITE-RESPONSE-LOST");
    } catch (const std::system_error &) {
        throw CodecError("WRITE-RESPONSE-LOST");
    }
} catch (const std::system_error &) {
    throw CodecError("ADAPTER-IO");
}

}
