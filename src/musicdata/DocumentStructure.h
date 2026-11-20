#pragma once

#include "Framing.h"

namespace muzaiten::musicdata {

enum class ValueProfile { Core, Muzaiten };

struct StructureOptions {
    ValueProfile profile = ValueProfile::Core;
    std::optional<std::uint64_t> decodedBudget;
    std::size_t recordValueBudget = 16 * 1024 * 1024;
};

// Returns the carrier after integrity, shape and ordering checks reach EOF.
[[nodiscard]] Carrier checkDocumentStructure(std::istream &input, StructureOptions options = {});

}
