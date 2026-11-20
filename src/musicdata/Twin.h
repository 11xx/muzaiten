#pragma once

#include "Cbor.h"

#include <memory_resource>

namespace muzaiten::musicdata {

// Convert exactly one canonical record and one LF-terminated JSON value.
[[nodiscard]] std::string dumpTwinRecord(ByteView record);
[[nodiscard]] Bytes buildTwinRecord(std::string_view line,
    std::pmr::memory_resource *scratch = std::pmr::get_default_resource());
[[nodiscard]] std::pmr::string dumpTwinRecord(ByteView record, std::pmr::memory_resource *scratch);

// Plain JSON strings, arrays and objects with unique member names.
Value parseRequestJson(std::string_view input, std::pmr::memory_resource *scratch);

}
