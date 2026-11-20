#pragma once

#include "Cbor.h"
#include "CodecError.h"

#include <compare>

namespace muzaiten::musicdata {

// Wire order spans [-2^64, 2^64-1]. The negative half is biased so both
// halves compare in increasing order without narrowing to a signed type.
struct ViewTime {
    bool nonnegative;
    std::uint64_t order;

    static ViewTime read(const Value *value)
    {
        if (value) {
            if (const auto *time = std::get_if<std::uint64_t>(&value->data)) return {true, *time};
            if (const auto *time = std::get_if<Negative>(&value->data)) return {false, ~time->argument};
        }
        throw CodecError("VIEW-TIME");
    }

    auto operator<=>(const ViewTime &) const = default;
};

}
