#pragma once

// Search folding: the phonetic / ASCII-leaning normalization engine.
//
// Maps arbitrary Unicode text toward a lowercase, ASCII-leaning form so that
// search matches by sound/shape rather than by encoding. It is the single
// normalization point shared by the index (haystack) and the query parser
// (needle): fold both sides with the same function and the matcher (orderless
// AND, fzf fuzzy, anchors, exclusions) works on folded text unchanged.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Search::Fold {

// Revision of the fold pipeline. cacheSignature() mixes it with a digest of
// the compiled tables; the on-disk search cache stores folded norms, so a
// change to either must invalidate it.
inline constexpr std::uint32_t kVersion = 10;

// Separates the alternative folded forms of one field inside a search norm
// (the display text's fold, its alternate readings, then a sort name's).
// The fold drops control characters, so no folded needle can contain the
// separator and a plain substring never spans segments.
inline constexpr char kSegmentSeparator = '\x1F';

// Folded UTF-8 text plus a map from each folded Unicode code point back to the
// code-point index of the source character it derived from. Used by
// highlighting to project match positions (computed in folded space) onto the
// original display string.
struct FoldResult {
    std::string text;
    std::vector<int> srcIndex;
};

struct Census {
    int positions = 0;
    std::uint64_t product = 1;
    int variants = 1;
    bool capped = false;
    std::size_t alternateUnits = 0;
};

// Counts the Han reading positions and the folded alternate text of one value.
Census census(std::string_view src);

// The primary fold with the source-index map.
FoldResult fold(std::string_view src);

// The primary fold without the index map: the query-side hot path. Produces
// text identical to fold(src).text.
std::string foldText(std::string_view src);

// The primary fold followed by each distinct alternate reading, joined by
// kSegmentSeparator: the index-side form of a field.
std::string foldSegments(std::string_view src);

// Every distinct fold with its index map, primary first, in the order
// foldSegments() joins them.
std::vector<FoldResult> foldAll(std::string_view src);

// Identifies the fold's output for cache invalidation.
std::uint32_t cacheSignature();

} // namespace Search::Fold
