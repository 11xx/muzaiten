#pragma once

#include "TransformRecords.h"

namespace muzaiten::musicdata {

bool immutableRecord(RecordKind kind);
void joinAdapterAssertion(RecordKind kind, Value &held, Value &incoming);

using MemberClaim = std::function<void(std::string_view, const Value &)>;
// Returns whether the held body changed. Excluded members are controlled by
// the selected document, such as the source index in an occurrence passage.
bool joinAdapterFields(Value &held, Value &incoming, const MemberClaim &claim,
    std::string_view excluded);

}
