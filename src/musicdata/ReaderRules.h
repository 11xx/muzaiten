#pragma once

#include "CodecError.h"
#include "DocumentTraversal.h"

#include <glib.h>
#include <memory_resource>
#include <optional>

namespace muzaiten::musicdata {

inline void requireRule(bool condition, const char *rule)
{
    if (!condition)
        throw CodecError(rule);
}

template<class T>
const T *get(const Value *value)
{
    return value ? std::get_if<T>(&value->data) : nullptr;
}

inline const Value::Array &items(const Value *value)
{
    static const Value::Array empty;
    const auto *array = get<Value::Array>(value);
    return array ? *array : empty;
}

inline const Value *member(const Value *value, std::string_view key)
{
    return value ? member(*value, key) : nullptr;
}

inline std::string_view text(const Value *value)
{
    return value ? asText(*value) : std::string_view{};
}

inline bool marked(const Value *value)
{
    return value && isWithheld(*value);
}

inline std::string_view prefix(std::string_view id)
{
    return id.substr(0, id.rfind('_'));
}

class RetainedBudget final : public std::pmr::memory_resource {
public:
    explicit RetainedBudget(std::size_t limit) : remaining(limit), total(limit) {}
    std::size_t peakBytes() const { return peak; }
    void admit(std::size_t bytes) const { requireRule(bytes <= remaining, "RESOURCE-REFUSED"); }

private:
    void *do_allocate(std::size_t size, std::size_t alignment) override
    {
        admit(size);
        auto *result = std::pmr::new_delete_resource()->allocate(size, alignment);
        remaining -= size;
        if (total - remaining > peak)
            peak = total - remaining;
        return result;
    }

    void do_deallocate(void *memory, std::size_t size, std::size_t alignment) override
    {
        std::pmr::new_delete_resource()->deallocate(memory, size, alignment);
        remaining += size;
    }

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override
    {
        return this == &other;
    }

    std::size_t remaining;
    std::size_t total;
    std::size_t peak = 0;
};

class Sha256 {
public:
    Sha256();
    void add(ByteView bytes);
    void addText(std::string_view value);
    void addIndex(std::uint64_t value);
    Digest finish();

private:
    std::unique_ptr<GChecksum, decltype(&g_checksum_free)> hash;
};

Digest valueDigest(const Value &value);
Digest linkKey(const Value &body);
Digest linkKey(std::string_view from, std::string_view relation, std::string_view to);

bool oneOf(std::string_view value, std::string_view choices);
std::string_view identifierSubjectKind(std::string_view key);
std::string_view identifierNamespace(std::string_view key);
std::string normalizeIdentifierNamespace(std::string_view name);
std::optional<std::string> normalizeIdentifier(std::string_view spelling, bool query);
bool isMetadataField(std::string_view subject, std::string_view field);
bool isCatalogueSource(std::string_view service, std::string_view item);
struct ServiceItemProfile {
    std::string_view service;
    std::string_view item;
    std::string_view subject;
    std::string_view keyPattern;
};
bool isRegisteredService(std::string_view service);
std::optional<ServiceItemProfile> registeredServiceItem(std::string_view service, std::string_view item);
bool matchesRegisteredServiceKey(std::string_view service, std::string_view item, std::string_view key);
std::optional<ServiceItemProfile> matchRegisteredServiceIdentifier(
    std::string_view identifier, std::string_view *keyOut = nullptr);
bool aliasRelation(std::string_view relation);
bool referenceRelation(std::string_view relation);
bool markableMember(std::string_view kind, std::string_view path);
bool witnessMatches(std::string_view history, std::string_view witness);
void checkSemanticRecord(RecordKind kind, const Value &body);

struct SharePolicy {
    bool personal = false;
    bool unclassified = false;
    [[nodiscard]] bool admits(std::string_view classification) const;
};

[[nodiscard]] bool privateDerived(const Value &link);
[[nodiscard]] Value withholding(std::string_view classification);
[[nodiscard]] bool redactSharing(RecordKind kind, Value &body, Carrier carrier,
    ValueProfile profile, SharePolicy policy);

class SharingRules {
public:
    explicit SharingRules(const Value &header, Carrier carrier);
    void check(RecordKind kind, const Value &body, ValueProfile profile) const;
    [[nodiscard]] bool enabled() const { return sharing; }
    [[nodiscard]] SharePolicy sharePolicy() const { return policy; }

private:
    void admit(std::string_view category) const;
    bool sharing = false;
    SharePolicy policy;
};

}
