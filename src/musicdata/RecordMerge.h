#pragma once

#include "TransformRecords.h"

namespace muzaiten::musicdata {

bool immutableRecord(RecordKind kind);
void joinImmutableRecord(RecordKind kind, Value &held, Value &incoming);

using MemberClaim = std::function<void(std::string_view, const Value &)>;
// Returns whether the held body changed. Excluded members are controlled by
// the selected document, such as the source index in an occurrence passage.
bool joinEntityFields(Value &held, Value &incoming, const MemberClaim &claim,
    std::string_view excluded);

struct MemberClaimSource {
    Carrier carrier;
    std::string_view origin, generation, playlist;
    std::string_view lineage() const { return origin.empty() ? playlist : origin; }
};

Digest memberClaimSignature(std::string_view subject, std::string_view field, const Value &value,
    const MemberClaimSource &source);
Value makeMemberClaim(std::string_view id, std::string_view subject, std::string_view field, const Value &value,
    const MemberClaimSource &source, std::size_t valueBudget);

}
