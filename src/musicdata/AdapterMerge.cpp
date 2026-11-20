#include "AdapterMerge.h"

namespace muzaiten::musicdata {
namespace {

unsigned protection(const Value &value)
{
    const auto label = text(std::get<Tag>(value.data).item.get());
    if (label == "private")
        return 3;
    if (label == "personal")
        return 2;
    return label == "unclassified" ? 1 : 0;
}

void joinMembers(RecordKind kind, std::string_view id, Value &held, Value &incoming, std::string_view container)
{
    const auto conflict = [&](const std::string &path) {
        throw CodecError("ADAPTER-IMMUTABLE " + std::string(id) + " " + path);
    };
    for (const auto &[key, value] : std::get<Value::Map>(held.data)) {
        const auto name = asText(key);
        if (!member(incoming, name))
            conflict(std::string(container) + std::string(name));
    }
    for (auto &[key, value] : std::get<Value::Map>(incoming.data)) {
        const auto name = asText(key);
        const auto path = std::string(container) + std::string(name);
        auto *old = editMember(held, name);
        if (!old)
            conflict(path);
        if (name == "attribution" && container.empty()) {
            joinMembers(kind, id, *old, value, "attribution.");
        } else if (encodeRecord(*old) != encodeRecord(value)) {
            const bool left = marked(old), right = marked(&value);
            if (!markableMember(recordName(kind), path) || (!left && !right))
                conflict(path);
            if (left && (!right || protection(value) > protection(*old)))
                *old = std::move(value);
        }
    }
}

}

bool immutableRecord(RecordKind kind)
{
    using enum RecordKind;
    return kind == History || kind == Listen || kind == Annotation || kind == Link || kind == Evidence || kind == Ext;
}

void joinAdapterAssertion(RecordKind kind, Value &held, Value &incoming)
{
    joinMembers(kind, textMember(held, "id"), held, incoming, {});
}

bool joinAdapterFields(Value &held, Value &incoming, const MemberClaim &claim, std::string_view excluded)
{
    bool changed = false;
    for (auto &[key, value] : std::get<Value::Map>(incoming.data)) {
        const auto name = asText(key);
        if (name == "id" || (!excluded.empty() && oneOf(name, excluded)))
            continue;
        const auto *old = member(held, name);
        if (!old) {
            setMember(held, name, std::move(value));
            changed = true;
        } else if (!marked(&value) && !std::holds_alternative<std::monostate>(value.data)) {
            if (marked(old) || std::holds_alternative<std::monostate>(old->data)) {
                setMember(held, name, std::move(value));
                changed = true;
            } else if (encodeRecord(*old) != encodeRecord(value)) {
                claim(name, value);
            }
        }
    }
    return changed;
}

}
