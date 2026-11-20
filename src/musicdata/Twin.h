#pragma once

#include "Cbor.h"

namespace muzaiten::musicdata {

// Convert exactly one canonical record and one LF-terminated JSON value.
[[nodiscard]] std::string dumpTwinRecord(ByteView record);
[[nodiscard]] Bytes buildTwinRecord(std::string_view line);

}
