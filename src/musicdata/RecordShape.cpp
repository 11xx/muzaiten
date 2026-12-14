#include "RecordShape.h"

#include "CodecError.h"
#include "TypeId.h"

#include <algorithm>
#include <array>
#include <glib.h>
#include <memory>

namespace muzaiten::musicdata {
namespace {

using Rule = unsigned;

enum class Op {
    Any, Text, Bytes, Uint, Int, Bool, Null, Map, Array, Tuple, Choice, Opt,
    Tag, Pattern, Extensions, Literal, Id, Size, Range
};

struct Node {
    Op op;
    unsigned first;
    unsigned count;
    std::uint64_t low;
    std::uint64_t high;
    std::string_view text;
};

struct Edge {
    Rule rule;
    std::string_view key;
    bool required;
};

struct Shape {
    std::string_view record;
    std::string_view kind;
    std::string_view subject;
    Rule value;
    std::string_view classification;
    std::string_view diagnostic;
};

#include "Shapes.inc"

struct RecordRule {
    std::string_view name;
    Rule rule;
};

constexpr RecordRule records[]{
    {"header", rule_header}, {"artist", rule_artist}, {"work", rule_work},
    {"release_group", rule_release_group}, {"release", rule_release}, {"recording", rule_recording},
    {"listing", rule_listing}, {"connection", rule_connection}, {"file", rule_file},
    {"artwork", rule_artwork}, {"mark", rule_mark}, {"collection", rule_collection}, {"member", rule_member},
    {"history", rule_history}, {"listen", rule_listen}, {"evidence", rule_evidence}, {"link", rule_link},
    {"annotation", rule_annotation}, {"ext", rule_ext}, {"section", rule_section},
    {"occurrence", rule_occurrence}, {"former", rule_former}, {"version", rule_version},
    {"revision", rule_revision}, {"trace", rule_trace}, {"baseline", rule_baseline},
    {"proposal", rule_proposal}, {"binding", rule_binding}, {"trailer", rule_trailer},
};
static_assert(std::size(records) == static_cast<unsigned>(RecordKind::Count));

using Diagnostic = const char *;
constexpr Diagnostic schemaError = "REC-SCHEMA";

void require(bool condition, Diagnostic reason)
{
    if (!condition)
        throw CodecError(reason);
}

bool regexMatches(GRegex *pattern, std::string_view text)
{
    GError *error = nullptr;
    const bool match = g_regex_match_full(pattern, text.empty() ? "" : text.data(),
                                          static_cast<gssize>(text.size()), 0,
                                          G_REGEX_MATCH_DEFAULT, nullptr, &error);
    if (error) {
        g_error_free(error);
        throw CodecError("RESOURCE-REFUSED");
    }
    return match;
}

using Regex = std::unique_ptr<GRegex, decltype(&g_regex_unref)>;

Regex compileRegex(std::string_view pattern)
{
    const auto anchored = "\\A(?:" + std::string(pattern) + ")\\z";
    Regex regex(g_regex_new(anchored.c_str(), G_REGEX_RAW, G_REGEX_MATCH_DEFAULT, nullptr),
                g_regex_unref);
    if (!regex)
        throw CodecError("SCHEMA-PATTERN");
    return regex;
}

bool matchesPattern(Rule rule, std::string_view text)
{
    static const auto patterns = [] {
        std::vector<Regex> result;
        result.reserve(std::size(nodes));
        for (const auto &node : nodes) {
            if (node.op == Op::Pattern || node.op == Op::Extensions)
                result.push_back(compileRegex(node.text));
            else
                result.emplace_back(nullptr, g_regex_unref);
        }
        return result;
    }();
    return regexMatches(patterns[rule].get(), text);
}

bool oneOf(std::string_view text, std::string_view choices)
{
    while (!choices.empty()) {
        const auto delimiter = choices.find('|');
        if (text == choices.substr(0, delimiter))
            return true;
        if (delimiter == choices.npos)
            break;
        choices.remove_prefix(delimiter + 1);
    }
    return false;
}

Diagnostic identity(const Value &value, std::string_view expected)
{
    try {
        const auto id = TypeId::parse(asText(value));
        if (id.prefix.empty())
            return "ID-TYPEID";
        if (expected != "*" && !oneOf(id.prefix, expected))
            return "ID-KIND";
    } catch (const CodecError &) {
        return "ID-TYPEID";
    }
    return nullptr;
}

bool withheld(const Value &value)
{
    const auto *tag = std::get_if<Tag>(&value.data);
    return tag && tag->number == nodes[rule_withheld].low;
}

Diagnostic match(Rule rule, const Value &value);

Diagnostic matchMap(const Node &node, const Value::Map &map)
{
    const auto fields = std::span(edges).subspan(node.first, node.count);
    const auto rest = std::ranges::find(fields, std::string_view{}, &Edge::key);
    std::uint64_t seen = 0;
    for (const auto &[key, child] : map) {
        if (!std::holds_alternative<std::string>(key.data))
            return schemaError;
        const auto name = asText(key);
        auto field = name.empty() ? fields.end() : std::ranges::find(fields, name, &Edge::key);
        if (field == fields.end())
            field = rest;
        if (field == fields.end())
            return schemaError;
        if (const auto error = match(field->rule, child))
            return error;
        seen |= std::uint64_t{1} << static_cast<unsigned>(field - fields.begin());
    }
    for (unsigned i = 0; i < fields.size(); ++i) {
        if (fields[i].required && !(seen & (std::uint64_t{1} << i)))
            return schemaError;
    }
    return nullptr;
}

Diagnostic match(Rule rule, const Value &value)
{
    const auto &node = nodes[rule];
    if (node.op == Op::Any)
        return nullptr;
    if (node.op == Op::Opt) {
        if (withheld(value))
            return match(node.first, value);
        if (std::holds_alternative<std::monostate>(value.data))
            return nullptr;
        return match(node.count, value);
    }
    if (node.op == Op::Choice) {
        Diagnostic best = schemaError;
        for (const auto &edge : std::span(edges).subspan(node.first, node.count)) {
            const auto error = match(edge.rule, value);
            if (!error)
                return nullptr;
            if (error != schemaError)
                best = error;
        }
        return best;
    }
    if (withheld(value) && rule != rule_withheld)
        return node.op == Op::Id ? "PRIV-WITHHELD-REQUIRED" : schemaError;

    switch (node.op) {
    case Op::Text:
        return std::holds_alternative<std::string>(value.data) ? nullptr : schemaError;
    case Op::Bytes:
        return std::holds_alternative<Bytes>(value.data) ? nullptr : schemaError;
    case Op::Uint:
        return std::holds_alternative<std::uint64_t>(value.data) ? nullptr : schemaError;
    case Op::Int:
        return std::holds_alternative<std::uint64_t>(value.data)
            || std::holds_alternative<Negative>(value.data) ? nullptr : schemaError;
    case Op::Bool:
        return std::holds_alternative<bool>(value.data) ? nullptr : schemaError;
    case Op::Null:
        return std::holds_alternative<std::monostate>(value.data) ? nullptr : schemaError;
    case Op::Map:
        if (const auto *map = std::get_if<Value::Map>(&value.data))
            return matchMap(node, *map);
        return schemaError;
    case Op::Array:
    case Op::Tuple: {
        const auto *array = std::get_if<Value::Array>(&value.data);
        if (!array || (node.op == Op::Tuple && array->size() != node.count))
            return schemaError;
        for (std::size_t i = 0; i < array->size(); ++i) {
            const auto child = node.op == Op::Array ? node.first : edges[node.first + i].rule;
            if (const auto error = match(child, (*array)[i]))
                return error;
        }
        return nullptr;
    }
    case Op::Tag:
        if (const auto *tag = std::get_if<Tag>(&value.data); tag && tag->number == node.low) {
            if (const auto error = match(node.first, *tag->item))
                return rule == rule_withheld ? "PRIV-WITHHELD-PAYLOAD" : error;
            return nullptr;
        }
        return schemaError;
    case Op::Pattern:
        return std::holds_alternative<std::string>(value.data)
            && matchesPattern(rule, asText(value)) ? nullptr : schemaError;
    case Op::Extensions:
        if (const auto *map = std::get_if<Value::Map>(&value.data)) {
            for (const auto &[key, child] : *map) {
                if (!matchesPattern(rule, asText(key)))
                    return "EXT-NAME";
            }
            return nullptr;
        }
        return "EXT-NAME";
    case Op::Literal:
        return asText(value) == node.text && std::holds_alternative<std::string>(value.data)
            ? nullptr : schemaError;
    case Op::Id:
        return std::holds_alternative<std::string>(value.data) ? identity(value, node.text) : schemaError;
    case Op::Size:
        if (const auto *bytes = std::get_if<Bytes>(&value.data); bytes && bytes->size() == node.low)
            return nullptr;
        return schemaError;
    case Op::Range:
        if (const auto *n = std::get_if<std::uint64_t>(&value.data); n && *n >= node.low && *n <= node.high)
            return nullptr;
        return schemaError;
    case Op::Any:
    case Op::Choice:
    case Op::Opt:
        break;
    }
    return schemaError;
}

void check(Rule rule, const Value &value, Diagnostic diagnostic = schemaError)
{
    if (const auto error = match(rule, value))
        throw CodecError(error == schemaError ? diagnostic : error);
}

void checkRegisteredValue(std::string_view record, const Value &body, ValueProfile profile)
{
    const auto name = textMember(body, "kind");
    require(isKindName(name), record == "ext" ? "EXT-RECORD" : "KIND-NAME");
    bool profileKind = false;
    for (const auto &shape : shapes) {
        if (!shape.classification.empty() && shape.kind == name)
            profileKind = true;
        if (shape.record != record || shape.kind != name)
            continue;
        if (!shape.classification.empty()) {
            if (profile == ValueProfile::Core)
                continue;
            const auto declared = textMember(body, "class");
            require(declared == shape.classification || declared == "private", "PROFILE-CLASS");
        }
        const auto &subject = *member(body, "subject");
        const auto subjectError = name == "rating/1" ? "RATING-SUBJECT" : shape.diagnostic.data();
        require(!identity(subject, shape.subject), subjectError);
        if (const auto *value = member(body, "value")) {
            if (record == "annotation") {
                if (textMember(body, "state") == "set") {
                    if (withheld(*value))
                        check(rule_withheld, *value);
                    else {
                        check(shape.value, *value, shape.diagnostic.data());
                        if (name == "comment/1")
                            require(!asText(*value).empty(), "COMMENT-SHAPE");
                    }
                }
            } else {
                check(shape.value, *value, shape.diagnostic.data());
            }
        }
        return;
    }
    require(profile != ValueProfile::Muzaiten || !profileKind, "PROFILE-SHAPE");
}

void digestMember(const Value &body, Diagnostic error)
{
    if (std::holds_alternative<Value::Map>(body.data)) {
        const auto *generation = member(body, "generation");
        const auto *digest = member(body, "sha256");
        require(generation && !identity(*generation, "generation")
                    && digest && std::holds_alternative<Bytes>(digest->data)
                    && std::get<Bytes>(digest->data).size() == 32,
                error);
    }
}

void checkScope(const Value &scope, Diagnostic error)
{
    for (const auto &[key, value] : std::get<Value::Map>(scope.data)) {
        const auto name = asText(key);
        const auto prefix = name == "histories" ? std::string_view("history") : name.substr(0, name.size() - 1);
        std::string_view previous;
        for (const auto &item : std::get<Value::Array>(value.data)) {
            const auto current = asText(item);
            require(!identity(item, prefix) && current > previous, error);
            previous = current;
        }
    }
}

void checkHeader(const Value &body, Carrier carrier)
{
    require(member(body, "draft"), "DRAFT-ABSENT");
    const auto *draft = std::get_if<std::uint64_t>(&member(body, "draft")->data);
    require(draft && *draft == 6, "DRAFT-MISMATCH");
    const auto profile = textMember(body, "profile");
    require(profile == "private" || profile == "sharing", "HEADER-PROFILE");
    if (const auto *origin = member(body, "origin"); origin && !asText(*origin).empty())
        require(!identity(*origin, "origin"), "HEADER-PROVENANCE");
    if (carrier == Carrier::Mzt) {
        check(rule_header, body);
        require(oneOf(textMember(body, "kind"), "playlist|queue"), schemaError);
    } else {
        const bool history = carrier == Carrier::Mhm;
        const auto error = history ? "MHM-HEADER" : "MLB-HEADER";
        check(history ? rule_mhm_header : rule_mlb_header, body, error);
        if (const auto *previous = member(body, history ? "previous" : "base"))
            digestMember(*previous, history ? "HEADER-PROVENANCE" : error);
        checkScope(*member(body, "inventory"), error);
        if (history)
            checkScope(*member(body, "selection"), error);
        for (const auto &[key, status] : std::get<Value::Map>(member(body, "coverage")->data))
            require(oneOf(asText(status), "complete|partial"), error);
        if (const auto *omissions = member(body, "omissions")) {
            for (const auto &omission : std::get<Value::Array>(omissions->data)) {
                const auto kind = textMember(omission, "kind");
                require(oneOf(kind, "class-omitted|superseded-dropped|evidence-dropped|other")
                            && bool(member(omission, "class")) == (kind == "class-omitted")
                            && (kind != "class-omitted" || oneOf(textMember(omission, "class"),
                                "public|personal|private|unclassified")), error);
            }
        }
    }
    if (const auto *requirements = member(body, "requires"))
        require(std::get<Value::Array>(requirements->data).empty(), "HEADER-REQUIRES");
}

}

std::string_view recordName(RecordKind kind)
{
    return records[static_cast<unsigned>(kind)].name;
}

RecordKind recordKind(std::string_view name)
{
    const auto position = std::ranges::find(records, name, &RecordRule::name);
    require(position != std::end(records), "REC-KIND");
    return static_cast<RecordKind>(position - std::begin(records));
}

const Value *member(const Value &value, std::string_view key)
{
    if (const auto *map = std::get_if<Value::Map>(&value.data)) {
        for (const auto &[name, child] : *map) {
            if (asText(name) == key)
                return &child;
        }
    }
    return nullptr;
}

std::string_view asText(const Value &value)
{
    if (const auto *text = std::get_if<std::string>(&value.data))
        return *text;
    return {};
}

std::string_view textMember(const Value &body, std::string_view key)
{
    const auto *value = member(body, key);
    return value ? asText(*value) : std::string_view{};
}

bool isWithheld(const Value &value)
{
    return withheld(value);
}

bool isKindName(std::string_view text)
{
    static const auto grammar = compileRegex(kindPattern);
    return regexMatches(grammar.get(), text);
}

bool isOwnedToken(std::string_view text)
{
    return matchesPattern(rule_owned_token, text);
}

bool isReorderSort(const Value &value)
{
    return !match(rule_reorder_sort, value);
}

MemberDisposition memberDisposition(RecordKind kind, Carrier carrier, std::string_view path)
{
    Rule rule = records[static_cast<unsigned>(kind)].rule;
    if (kind == RecordKind::Header) {
        if (carrier == Carrier::Mhm)
            rule = rule_mhm_header;
        if (carrier == Carrier::Mlb)
            rule = rule_mlb_header;
    }
    while (!path.empty()) {
        if (nodes[rule].op == Op::Opt)
            rule = nodes[rule].count;
        const auto &node = nodes[rule];
        const auto dot = path.find('.');
        const auto name = path.substr(0, dot);
        if (node.op == Op::Array && name == "*") {
            rule = node.first;
        } else if (node.op == Op::Map) {
            const auto fields = std::span(edges).subspan(node.first, node.count);
            const auto field = std::ranges::find(fields, name, &Edge::key);
            if (field == fields.end())
                break;
            if (dot == path.npos) {
                if (nodes[field->rule].op == Op::Opt)
                    return MemberDisposition::Withhold;
                if (!field->required)
                    return MemberDisposition::Optional;
                break;
            }
            rule = field->rule;
        } else {
            break;
        }
        path.remove_prefix(dot == path.npos ? path.size() : dot + 1);
    }
    return MemberDisposition::Required;
}

std::string_view registeredValueClass(RecordKind kind, std::string_view name, ValueProfile profile)
{
    if (profile == ValueProfile::Muzaiten) {
        const auto record = recordName(kind);
        for (const auto &shape : shapes)
            if (shape.record == record && shape.kind == name)
                return shape.classification;
    }
    return {};
}

void checkRecordShape(RecordKind kind, const Value &body, Carrier carrier, ValueProfile profile)
{
    if (kind == RecordKind::Header) {
        checkHeader(body, carrier);
        return;
    }
    check(records[static_cast<unsigned>(kind)].rule, body);
    if (kind == RecordKind::Evidence || kind == RecordKind::Annotation || kind == RecordKind::Ext)
        checkRegisteredValue(recordName(kind), body, profile);
    if (kind == RecordKind::Link
        && std::ranges::find(referenceRelations, textMember(body, "relation")) != std::end(referenceRelations))
        check(rule_id, *member(body, "to"));
    if (kind == RecordKind::Section)
        require(oneOf(textMember(body, "kind"), "playlist|queue"), "MLB-SECTION");
    if (kind == RecordKind::Evidence
        && oneOf(textMember(body, "kind"), "catalogue-image/1|catalogue-metadata/1")) {
        if (const auto *ref = member(*member(body, "attribution"), "ref");
            ref && std::holds_alternative<std::string>(ref->data))
            require(!identity(*ref, "listing"), "ID-KIND");
    }
}

}
