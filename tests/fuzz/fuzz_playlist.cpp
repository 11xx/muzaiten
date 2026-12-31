#include "FuzzTarget.h"

#include "playlist/PlaylistImport.h"

#include <string>

// Reads the same text as every playlist format.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    const std::string input(fuzz::text(data, size));
    using enum PlaylistImport::Format;
    for (const auto format : {Auto, PlainText, M3U, Csv, Jsonl}) {
        PlaylistImport::ImportHeader header;
        for (const auto &entry : PlaylistImport::parse(input, format, &header)) {
            fuzz::require(entry.durationMs >= 0, "a length is never negative");
            static_cast<void>(PlaylistImport::normalizeForMatch(entry.title));
            static_cast<void>(PlaylistImport::stripTitleNoise(entry.title));
        }
    }
    return 0;
}
