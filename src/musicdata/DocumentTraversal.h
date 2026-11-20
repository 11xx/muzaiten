#pragma once

#include "RecordShape.h"

#include <array>

namespace muzaiten::musicdata {

using Digest = std::array<std::uint8_t, 32>;

struct RecordVisitor {
    virtual ~RecordVisitor() = default;
    virtual void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) = 0;
    virtual void finish(const Digest &trailerDigest) = 0;
};

Carrier traverseDocument(std::istream &input, StructureOptions options, RecordVisitor *visitor,
    std::optional<std::uint64_t> *remaining = nullptr);

}
