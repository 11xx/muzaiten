#pragma once

// C++ port of the fzf matching algorithms (algo.go / calculateScore).
//
// References:
//   github.com/junegunn/fzf (src/algo/algo.go, MIT licence)
//
// Two algorithms are provided:
//   exactMatchNaive: optimal substring search with boundary bonuses.
//   fuzzyMatchV2: modified Smith-Waterman DP, finds the highest-scoring
//                 subsequence. Used only when fuzzy mode is toggled on.
//
// Both return a MatchResult{start, end, score, positions} where start, end,
// and positions are Unicode code-point indices (identical to byte indices on
// ASCII text). When positions are not needed pass withPositions=false.

#include <cstdint>
#include <string_view>
#include <vector>

namespace Search {

struct MatchResult {
    int start = -1;      // -1 means no match
    int end   = -1;
    int score = 0;
    std::vector<int> positions;  // matched code-point indices (only filled when withPositions=true)

    bool matched() const { return start >= 0; }
};

// Scoring constants (identical to fzf defaults)
inline constexpr int scoreMatch        =  16;
inline constexpr int scoreGapStart     =  -3;
inline constexpr int scoreGapExtension =  -1;
inline constexpr int bonusBoundary     = scoreMatch / 2;    // 8
inline constexpr int bonusNonWord      = scoreMatch / 2;    // 8
inline constexpr int bonusCamel123     = bonusBoundary + scoreGapExtension;  // 7
inline constexpr int bonusConsecutive  = -(scoreGapStart + scoreGapExtension); // 4
inline constexpr int bonusFirstCharMultiplier = 2;

inline constexpr int16_t bonusBoundaryWhite     = static_cast<int16_t>(bonusBoundary + 2);
inline constexpr int16_t bonusBoundaryDelimiter = static_cast<int16_t>(bonusBoundary + 1);

// Exact (substring) match: all pattern characters must appear consecutively.
// pattern must already be lowercased when caseSensitive==false.
// Returns the best-scoring (highest boundary bonus) occurrence.
MatchResult exactMatchNaive(std::string_view text,
                            std::string_view pattern,
                            bool caseSensitive,
                            bool withPositions = false);

// Fuzzy (subsequence) match: finds the highest-scoring subsequence alignment.
// pattern must already be lowercased when caseSensitive==false.
MatchResult fuzzyMatchV2(std::string_view text,
                         std::string_view pattern,
                         bool caseSensitive,
                         bool withPositions = false);

// Convenience: run exact or fuzzy based on the fuzzyMode flag.
inline MatchResult matchTerm(std::string_view text,
                             std::string_view pattern,
                             bool caseSensitive,
                             bool fuzzyMode,
                             bool withPositions = false)
{
    if (fuzzyMode) {
        return fuzzyMatchV2(text, pattern, caseSensitive, withPositions);
    }
    return exactMatchNaive(text, pattern, caseSensitive, withPositions);
}

} // namespace Search
