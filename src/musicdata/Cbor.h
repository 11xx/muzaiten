#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace muzaiten::musicdata {

using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

inline constexpr unsigned maxCborDepth = 64;

// CBOR major type 1 represents -1 - argument, including -2^64.
struct Negative {
    std::uint64_t argument;
};

struct Value;
struct Tag {
    std::uint64_t number;
    std::unique_ptr<Value> item;
};

// Completing std::pair<Value, Value> inside Value's own members is ill-formed,
// and Clang refuses it. An entry that is defined after Value has no such cycle.
struct MapEntry;

struct Value {
    using Array = std::vector<Value>;
    using Map = std::vector<MapEntry>;
    std::variant<std::monostate, bool, std::uint64_t, Negative, Bytes, std::string, Array, Map, Tag> data;
};

struct MapEntry {
    Value first;
    Value second;
};

// Validate one item at the start of a sequence without materializing its values.
[[nodiscard]] std::size_t recordSize(ByteView sequence);
[[nodiscard]] Value decodeRecord(ByteView record);
// Admit one record against its owned value storage before allocating the tree.
[[nodiscard]] Value decodeRecord(ByteView record, std::size_t valueBudget, std::size_t *retainedBytes = nullptr);
// Admit and decode one item from a sequence, returning the original byte length.
[[nodiscard]] std::pair<Value, std::size_t> decodeNextRecord(ByteView sequence, std::size_t valueBudget);
[[nodiscard]] Bytes encodeRecord(const Value &value);

// Inspect the carrier discriminator in a previously validated whole record.
void checkCarrierHeader(ByteView record, std::string_view format);

}
