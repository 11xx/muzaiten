#pragma once

#include "AdapterViewGraph.h"
#include "TransformRecords.h"
#include "Twin.h"
#include "TypeId.h"

#include <algorithm>
#include <ostream>

namespace muzaiten::musicdata {

inline constexpr auto requestRule = "VIEW-REQUEST";
inline constexpr auto adapterResponseLimit = std::uint64_t{16} << 20;

ViewTrust readTrust(const Value *value, const char *rule = "VIEW-TRUST");

inline void checkFields(const Value &object, std::string_view allowed, const char *rule)
{
    const auto *map = get<Value::Map>(&object);
    requireRule(map && std::ranges::all_of(*map, [&](const auto &field) {
        return oneOf(asText(field.first), allowed);
    }), rule);
}

inline std::string_view requireText(const Value *field, const char *rule = requestRule)
{
    const auto *value = get<std::string>(field);
    requireRule(value, rule);
    return *value;
}

inline std::string_view requireId(const Value *field, std::string_view kind = {}, const char *rule = requestRule)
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

    void optionalText(std::string_view value)
    {
        if (value.empty())
            literal("null");
        else
            text(value);
    }

    void number(std::size_t number) { literal(std::to_string(number)); }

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

using ViewIdSet = std::pmr::set<std::string_view>;

inline auto viewMembers(const ViewAliases &aliases, const std::string_view &subject)
{
    const auto component = aliases.component(subject);
    return component.empty() ? std::span(&subject, 1) : component;
}

inline bool isMetadataObservation(const Value &body)
{
    return oneOf(textMember(body, "kind"), "catalogue-metadata/1|private-metadata/1");
}

void outputListenView(std::string_view name, const Value &request, const ViewTrust &trust,
    AdapterViewGraph &graph, ViewHoldings &holdings, ViewOutput &out, TransformContext &context);
void outputIdentifierView(std::string_view name, const Value &request, const ViewTrust &trust,
    AdapterViewGraph &graph, ViewHoldings &holdings, ViewOutput &out, TransformContext &context);
void outputMetadataView(const Value &request, const ViewTrust &trust,
    AdapterViewGraph &graph, ViewHoldings &holdings, ViewOutput &out, TransformContext &context);

}
