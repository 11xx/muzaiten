#pragma once

// User-configurable ranking: an ordered list of criteria that re-sort matched
// search results (front-end), plus a list of exclusion rules (engine filter).

#include "core/MusicSort.h"
#include "native/JsonFwd.h"
#include "search/Exclusion.h"

#include <string>
#include <string_view>
#include <vector>

namespace Search {

enum class RankKind {
    Relevance,           // the engine's match score
    AudioQuality,        // lossless / sample-rate / bitrate composite
    PreferredDirectory,  // boost results whose path starts with `param`
    LibraryOrder,        // full MusicSort chain from a primary field
    MusicField,          // a single MusicSort field
};

struct RankRule {
    RankKind                 kind = RankKind::Relevance;
    MusicSort::SortField     field = MusicSort::SortField::AlbumArtist;
    std::string              param;
    MusicSort::SortDirection dir = MusicSort::SortDirection::Descending;
    bool                     enabled = true;

    bool operator==(const RankRule &) const = default;
};

struct RankConfig {
    std::vector<RankRule>    rules;
    std::vector<ExcludeRule> excludes;

    bool isEmpty() const { return rules.empty() && excludes.empty(); }

    static RankConfig defaultConfig();

    muzaiten::native::Json toJson() const;
    static RankConfig fromJson(const muzaiten::native::Json &obj);
    static RankConfig fromJsonString(std::string_view json);
    std::string toJsonString() const;

    static std::string rankKindToString(RankKind k);
    static RankKind rankKindFromString(std::string_view s, RankKind fallback);
};

} // namespace Search
