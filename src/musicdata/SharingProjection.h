#pragma once

#include "TransformRecords.h"

#include <set>

namespace muzaiten::musicdata {

using ExportNames = std::pmr::set<std::pmr::string, std::less<>>;

Value historyScope(const ExportNames &listeners, const ExportNames &histories);
void describePrivateHistory(Value &header, TransformRecords &records, TransformContext &context);
void projectSharingRecords(Carrier carrier, Value &header, TransformRecords &records, SharingOptions sharing,
    const ExportNames &knownDerived, TransformContext &context);

}
