#pragma once

#include "TransformRecords.h"

#include <set>

namespace muzaiten::musicdata {

using ExportNames = std::pmr::set<std::pmr::string, std::less<>>;

Value historyScope(const ExportNames &listeners, const ExportNames &histories);
void selectPrivatePlaylist(const Value &header, TransformRecords &records, TransformContext &context);
void describePrivateHistory(Value &header, TransformRecords &records, TransformContext &context);
void prunePrivateBundleExtensions(const Value &header, TransformRecords &records, TransformContext &context);
void projectSharingRecords(Carrier carrier, Value &header, TransformRecords &records, SharingOptions sharing,
    const ExportNames &knownDerived, TransformContext &context);
void redactSharingExtract(Value &header, TransformRecords &records, TransformContext &context);

}
