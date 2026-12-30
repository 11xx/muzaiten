#pragma once

// Search query grammar.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Search {

enum class TermKind {
    FreeText,        // match across the default haystack
    // field-restricted text
    ArtistText,
    AlbumArtistText,
    AlbumText,
    TitleText,
    PathText,
    FilenameText,
    CodecText,       // codec: free-text match
    // numeric tokens
    Year,
    Rating,          // 0 to 100
    DurationMs,      // compared in milliseconds (user enters m:ss or seconds)
    SampleRateHz,    // khz: / hz:
    BitrateKbps,     // kbps: / bitrate:
    Channels,        // ch:
    Extension,       // ext: (text match on codec/extension field)
};

enum class CompareOp { Eq, Ne, Lt, Le, Gt, Ge };

struct Term {
    TermKind     kind = TermKind::FreeText;
    CompareOp    op   = CompareOp::Eq;
    std::string  text;          // folded pattern for matching
    std::string  rawText;       // original casing (for display)
    bool         negate         = false;  // ! prefix
    bool         prefixAnchor   = false;  // ^ prefix
    bool         suffixAnchor   = false;  // $ suffix
    bool         forceExact     = false;  // ' prefix (no-op when not in fuzzy mode)
    bool         wordBoundary   = false;  // 'quoted' on both ends
    bool         orWithPrevious = false;  // joined to the previous term's group by |
    std::int64_t numericValue   = 0;      // parsed value for numeric tokens
};

inline bool isFuzzyTerm(const Term &term, bool fuzzyMode)
{
    if (!fuzzyMode || term.prefixAnchor || term.suffixAnchor || term.wordBoundary) return false;
    return term.negate ? term.forceExact : !term.forceExact;
}

struct SearchQuery {
    std::vector<Term> terms;
    // The words asked for without a field, an anchor or an alternative, in the
    // order they were typed. nameIsWholeQuery says that nothing else was asked.
    std::vector<std::string> nameWords;
    bool nameIsWholeQuery = false;
    bool isEmpty() const { return terms.empty(); }

    static SearchQuery parse(std::string_view queryString);
};

bool narrows(const SearchQuery &before, const SearchQuery &after);

std::string quoteFieldValue(std::string_view raw);

} // namespace Search
