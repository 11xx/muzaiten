#include "FuzzTarget.h"

#include "native/Json.h"

// Whatever the parser accepts must survive a write and a second read. IPC,
// settings and extension messages all pass through this pair.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    using namespace muzaiten::native;
    const auto first = parseJson(fuzz::text(data, size));
    if (!first) return 0;
    const std::string written = dumpJson(*first);
    const auto second = parseJson(written);
    fuzz::require(second.has_value(), "a written document can be read");
    fuzz::require(dumpJson(*second) == written, "writing is stable");
    fuzz::require(*second == *first, "a round trip keeps every value");
    return 0;
}
