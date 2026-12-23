#pragma once

#include "core/Track.h"

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

class LibraryScanner final {
public:
    LibraryScanner() = default;

    std::vector<Track> scan(const std::string &rootPath) const;
    static bool isSupportedAudioFile(std::string_view path);
    // Lowercased audio file suffixes (without the dot). Exposed so the parallel
    // walker can classify entries without extra path metadata queries per file.
    static const std::unordered_set<std::string> &supportedAudioExtensions();
};
