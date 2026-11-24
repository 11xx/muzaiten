#pragma once

#include "DocumentReader.h"
#include "DocumentTraversal.h"

namespace muzaiten::musicdata {

// Observer data is provisional until the entire strict read succeeds.
DocumentRead readObserved(std::size_t ancestorCount, ReaderOptions options,
    const std::function<std::istream &(std::size_t)> &streamAt, RecordVisitor *observer, bool bundle = false,
    std::optional<std::uint64_t> *remainingDecoded = nullptr);

// Use the same roots and edges as the validator on class-admitted records.
void selectProjectionRecords(Carrier carrier, const Value &header, const ReaderOptions &options,
    std::span<const ByteView> records, std::span<std::uint8_t> selected, const std::function<void()> &checkpoint);

// Void cross-key and cyclic claims do not supersede their stated parents.
void selectLinkHeads(const ReaderOptions &options, std::span<const ByteView> records,
    std::span<std::uint8_t> heads, const std::function<void()> &checkpoint);

}
