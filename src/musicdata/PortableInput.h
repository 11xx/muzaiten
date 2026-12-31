#pragma once

#include "DocumentTransform.h"
#include "DocumentTraversal.h"

namespace muzaiten::musicdata {

struct PortableInputLimits {
    std::uint64_t mztBytes = mztRouteSerializedLimit;
    std::uint64_t chainBytes = 2ULL << 30;
    std::uint64_t decodedBytes = 512ULL << 20;
    std::size_t graphBytes = 512ULL << 20;
    std::size_t ancestors = 64;
};

// The observer's records are provisional until this call returns. Each
// regular file is opened once and the observer receives the verified passage.
DocumentRead readPortableInput(const std::filesystem::path &tip,
    std::span<const std::filesystem::path> ancestors, RecordVisitor &visitor,
    const std::function<bool()> &cancelled = {}, const PortableInputLimits &limits = {});

// Copy a regular source to a new mode-0600 spool and debit the aggregate
// serialized budget. The recipient independently validates the spool.
void copyPortableInput(const std::filesystem::path &source, const std::filesystem::path &destination,
    std::uint64_t &remaining, const std::function<bool()> &cancelled = {},
    std::uint64_t mztBytes = mztRouteSerializedLimit);

}
