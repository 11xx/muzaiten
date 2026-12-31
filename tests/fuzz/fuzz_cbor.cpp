#include "FuzzTarget.h"

#include "musicdata/Cbor.h"
#include "musicdata/CodecError.h"

#include <algorithm>

// The format is canonical: one value has one encoding. An accepted record
// must therefore encode back to exactly the bytes it came from.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    using namespace muzaiten::musicdata;
    const ByteView record(data, size);
    try {
        const Value value = decodeRecord(record, 1 << 20);
        const Bytes encoded = encodeRecord(value);
        fuzz::require(std::ranges::equal(encoded, record), "an accepted record is canonical");
        fuzz::require(recordSize(record) == size, "both readers agree on the length");
    } catch (const CodecError &) {
    }
    return 0;
}
