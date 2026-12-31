#pragma once

// Search folding: the spellings a text can be found under.
//
// Maps arbitrary Unicode text to a lowercase, ASCII-leaning primary form plus
// its alternate readings, so that search matches by sound and shape rather
// than by encoding. It is the single normalization point shared by the index
// (haystack) and the query parser (needle): both sides go through it, and the
// matcher (orderless AND, fzf fuzzy, anchors, exclusions) works on folded text
// unchanged. The readings come from libfold (third_party/libfold), and the
// rest of the application calls it only through this header.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Search::Fold {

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

// The primary fold with the source-index map.
FoldResult fold(std::string_view src);

// The primary fold without the index map: the query-side hot path. Produces
// text identical to fold(src).text.
std::string foldText(std::string_view src);

// The primary fold followed by each distinct alternate reading, joined by
// kSegmentSeparator: the index-side form of a field. A long, ambiguous text
// has more combinations of readings than are kept; its primary fold is always
// there.
std::string foldSegments(std::string_view src);

// foldSegments() for the name of a song, artist or album. A name with signs
// that people leave out when typing adds itself without them: "Don't" also as
// dont, AC/DC as acdc, and "Simon & Garfunkel" with the word and.
std::string foldName(std::string_view src);

// That form without signs with its index map, or an empty one when the name
// has no such sign.
FoldResult foldWithoutSigns(std::string_view src);

// Every distinct fold with its index map, primary first, in the order
// foldSegments() joins them.
std::vector<FoldResult> foldAll(std::string_view src);

// Identifies the fold's output for cache invalidation: libfold's own signature
// (engine, tables and conventions) mixed with the revision of this layer.
std::uint64_t cacheSignature();

} // namespace Search::Fold
