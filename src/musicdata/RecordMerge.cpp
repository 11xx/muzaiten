#include "RecordMerge.h"

#include <chrono>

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
        if ((name == "attribution" || (kind == RecordKind::Mark && name == "span"))
            && container.empty() && get<Value::Map>(old) && get<Value::Map>(&value)) {
            joinMembers(kind, id, *old, value, name == "attribution" ? "attribution." : "span.");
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
    return kind == Mark || kind == History || kind == Listen || kind == Annotation
        || kind == Link || kind == Evidence || kind == Ext;
}

void joinImmutableRecord(RecordKind kind, Value &held, Value &incoming)
{
    joinMembers(kind, textMember(held, "id"), held, incoming, {});
}

bool joinEntityFields(Value &held, Value &incoming, const MemberClaim &claim, std::string_view excluded)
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

Digest memberClaimSignature(std::string_view subject, std::string_view field, const Value &value,
    const MemberClaimSource &source)
{
    Sha256 hash;
    hash.addText(subject);
    hash.addText(field);
    hash.add(valueDigest(value));
    hash.addText(source.lineage());
    hash.addIndex(static_cast<unsigned>(source.carrier));
    return hash.finish();
}

Value makeMemberClaim(std::string_view id, std::string_view subject, std::string_view field, const Value &value,
    const MemberClaimSource &source, std::size_t valueBudget)
{
    auto payload = object();
    setMember(payload, "member", stringValue(field));
    setMember(payload, "value", decodeRecord(encodeRecord(value), valueBudget));
    auto attribution = object();
    // A generation labels the first observation without creating another
    // claim for the same value exported again from an unspecified lineage.
    const auto label = source.lineage().empty() ? source.generation : source.lineage();
    if (!label.empty()) setMember(attribution, "label", stringValue(label));
    auto evidence = object();
    setMember(evidence, "id", stringValue(id));
    setMember(evidence, "subject", stringValue(subject));
    setMember(evidence, "kind", stringValue("claim/1"));
    setMember(evidence, "method", stringValue("import"));
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    setMember(evidence, "at", Value{static_cast<std::uint64_t>(now)});
    setMember(evidence, "value", std::move(payload));
    setMember(evidence, "attribution", std::move(attribution));
    return evidence;
}

}
