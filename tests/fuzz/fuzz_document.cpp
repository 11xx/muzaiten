#include "FuzzTarget.h"

#include "musicdata/CodecError.h"
#include "musicdata/DocumentReader.h"

#include <spanstream>

// MZT, MHM and MLB files come from other people. Any bytes must end in a
// verified document or a CodecError.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    using namespace muzaiten::musicdata;
    std::ispanstream input(std::span(reinterpret_cast<const char *>(data), size));
    ReaderOptions options;
    options.retainedBudget = 8 << 20;
    try {
        static_cast<void>(readDocument(input, std::move(options)));
    } catch (const CodecError &) {
    }
    return 0;
}
