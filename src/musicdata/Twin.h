#pragma once

#include "Cbor.h"

#include <memory_resource>

namespace muzaiten::musicdata {

// Convert exactly one canonical record and one LF-terminated JSON value.
[[nodiscard]] std::string dumpTwinRecord(ByteView record);
[[nodiscard]] Bytes buildTwinRecord(std::string_view line,
    std::pmr::memory_resource *scratch = std::pmr::get_default_resource());
[[nodiscard]] std::pmr::string dumpTwinRecord(ByteView record, std::pmr::memory_resource *scratch);

// Serialize a value at the given enclosing JSON depth without a trailing LF.
std::pmr::string dumpTwinValue(const Value &value, std::pmr::memory_resource *scratch, unsigned depth);

// Plain JSON values with exact integers and unique object member names.
Value parseRequestJson(std::string_view input, std::pmr::memory_resource *scratch, std::string_view twinMember = {});

}
