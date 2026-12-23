#pragma once

#include "core/Rating.h"

#include <cstdint>
#include <string>

struct Album {
    std::int64_t id = 0;
    std::string title;
    std::string albumArtistName;
    std::string date;
    std::string originalDate;  // original/first release year, if available in tags
    std::string representativeDir;
    std::string artworkCachePath;
    int trackCount = 0;
    int knownRatingCount = 0;
    int averageRating0To100 = -1;
    int effectiveRating0To100 = Rating::unset;
    bool hasUserRating = false;
    std::int64_t addedMtime = 0; // MAX(file_mtime) across tracks: proxy for "recently added"

    std::string browseId = {};
    std::string browseDetail = {};

    std::string selectionKey() const { return browseId.empty() ? title : browseId; }
    bool operator==(const Album &) const = default;
};
