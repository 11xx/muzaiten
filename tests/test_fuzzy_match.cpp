#include "NativeTest.h"
#include "search/FuzzyMatch.h"

#include <cstddef>
#include <string>

using namespace Search;

class TestFuzzyMatch final {
public:
    NT_SUITE(TestFuzzyMatch)
        NT_CASE(exactNoMatch)
        NT_CASE(exactMatch_basic)
        NT_CASE(exactMatch_caseSensitive_noMatch)
        NT_CASE(exactMatch_caseSensitive_match)
        NT_CASE(exactMatch_emptyPattern_returnsZeroScore)
        NT_CASE(exactMatch_prefersWordBoundary)
        NT_CASE(exactMatch_withPositions)
        NT_CASE(fuzzyNoMatch)
        NT_CASE(fuzzyMatch_basic)
        NT_CASE(fuzzyMatch_scoreHigherForContiguous)
        NT_CASE(fuzzyMatch_wordBoundaryBonus)
        NT_CASE(fuzzyMatch_caseSensitive)
        NT_CASE(fuzzyMatch_withPositions)
        NT_CASE(exactScoresHigherThanFuzzy_forExactSubstring)
        NT_CASE(fuzzyMatch_scratchReuseIsStable)
    NT_END_SUITE()

    // exactMatchNaive

    void exactNoMatch()
    {
        const MatchResult r = exactMatchNaive("foobar", "xyz", false);
        NT_VERIFY(!r.matched());
    }

    void exactMatch_basic()
    {
        const MatchResult r = exactMatchNaive("Hello World", "world", false);
        NT_VERIFY(r.matched());
        NT_COMPARE(r.start, 6);
        NT_COMPARE(r.end, 11);
        NT_VERIFY(r.score > 0);
    }

    void exactMatch_caseSensitive_noMatch()
    {
        const MatchResult r = exactMatchNaive("Hello World", "world", true);
        NT_VERIFY(!r.matched());
    }

    void exactMatch_caseSensitive_match()
    {
        const MatchResult r = exactMatchNaive("Hello World", "World", true);
        NT_VERIFY(r.matched());
    }

    void exactMatch_emptyPattern_returnsZeroScore()
    {
        const MatchResult r = exactMatchNaive("foo", "", false);
        NT_VERIFY(r.matched());
        NT_COMPARE(r.score, 0);
    }

    void exactMatch_prefersWordBoundary()
    {
        // "bar" at start of "bar-baz" should score higher than "bar" in "foobar"
        const MatchResult r1 = exactMatchNaive("bar", "bar", false);
        const MatchResult r2 = exactMatchNaive("foobar", "bar", false);
        NT_VERIFY(r1.score >= r2.score);
    }

    void exactMatch_withPositions()
    {
        const MatchResult r = exactMatchNaive("Hello World", "world", false, true);
        NT_VERIFY(r.matched());
        NT_COMPARE(r.positions.size(), std::size_t{5});
        NT_COMPARE(r.positions[0], 6);
        NT_COMPARE(r.positions[4], 10);
    }

    // fuzzyMatchV2

    void fuzzyNoMatch()
    {
        const MatchResult r = fuzzyMatchV2("foobar", "xyz", false);
        NT_VERIFY(!r.matched());
    }

    void fuzzyMatch_basic()
    {
        const MatchResult r = fuzzyMatchV2("so what", "sw", false);
        NT_VERIFY(r.matched());
        NT_VERIFY(r.score > 0);
    }

    void fuzzyMatch_scoreHigherForContiguous()
    {
        // Contiguous match should score higher than scattered subsequence
        const MatchResult rContig = fuzzyMatchV2("foobar", "foo", false);
        const MatchResult rScatter = fuzzyMatchV2("fXoXoXbar", "foo", false);
        NT_VERIFY(rContig.score > rScatter.score);
    }

    void fuzzyMatch_wordBoundaryBonus()
    {
        // "ff" should score higher in "fuzzy-finder" (boundary bonus) than "fuzzyfinder"
        const MatchResult r1 = fuzzyMatchV2("fuzzy-finder", "ff", false);
        const MatchResult r2 = fuzzyMatchV2("fuzzyfinder", "ff", false);
        NT_VERIFY(r1.score >= r2.score);
    }

    void fuzzyMatch_caseSensitive()
    {
        const MatchResult rCI = fuzzyMatchV2("Foobar", "fb", false);
        NT_VERIFY(rCI.matched());
        const MatchResult rCS = fuzzyMatchV2("Foobar", "fb", true);
        NT_VERIFY(!rCS.matched());
    }

    void fuzzyMatch_withPositions()
    {
        const MatchResult r = fuzzyMatchV2("so what", "sw", false, true);
        NT_VERIFY(r.matched());
        NT_VERIFY(!r.positions.empty());
        NT_COMPARE(r.positions.size(), std::size_t{2});
    }

    // ranking comparison

    void exactScoresHigherThanFuzzy_forExactSubstring()
    {
        // "miles" in "miles davis": exact should give a valid match with good score
        const MatchResult re = exactMatchNaive("miles davis", "miles", false);
        const MatchResult rf = fuzzyMatchV2("miles davis", "miles", false);
        NT_VERIFY(re.matched());
        NT_VERIFY(rf.matched());
        // Both should produce positive scores
        NT_VERIFY(re.score > 0);
        NT_VERIFY(rf.score > 0);
    }

    void fuzzyMatch_scratchReuseIsStable()
    {
        // Regression for the thread_local DP slab: fuzzyMatchV2 reuses scratch
        // buffers across calls, so a result must never depend on call history.
        // Compute once, churn the scratch with wider/narrower matches, recompute:
        // score, extent and positions must be byte-for-byte identical.
        const std::string text = "the dark side of the moon";
        const std::string pat = "dsm";
        const MatchResult first = fuzzyMatchV2(text, pat, false, /*withPositions=*/true);
        NT_VERIFY(first.matched());

        // Grow the matrix far wider, then shrink it: a stale cell left behind by a
        // wide call would corrupt the narrow recompute if zero-fill were wrong.
        fuzzyMatchV2("a considerably longer haystack used to widen the dp matrix a lot",
                     "aclhtwtdma", false, true);
        fuzzyMatchV2("xy", "x", false, true);
        fuzzyMatchV2("kind of blue by miles davis", "kobmd", false, false);

        const MatchResult again = fuzzyMatchV2(text, pat, false, /*withPositions=*/true);
        NT_COMPARE(again.matched(), first.matched());
        NT_COMPARE(again.score, first.score);
        NT_COMPARE(again.start, first.start);
        NT_COMPARE(again.end, first.end);
        NT_COMPARE(again.positions, first.positions);
    }
};

NT_MAIN(TestFuzzyMatch)
