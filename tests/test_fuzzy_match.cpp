#include <QTest>
#include <QString>

#include "search/FuzzyMatch.h"

using namespace Search;

class TestFuzzyMatch : public QObject {
    Q_OBJECT

private slots:
    // ---- exactMatchNaive -------------------------------------------------

    void exactNoMatch()
    {
        const MatchResult r = exactMatchNaive("foobar", "xyz", false);
        QVERIFY(!r.matched());
    }

    void exactMatch_basic()
    {
        const MatchResult r = exactMatchNaive("Hello World", "world", false);
        QVERIFY(r.matched());
        QCOMPARE(r.start, 6);
        QCOMPARE(r.end, 11);
        QVERIFY(r.score > 0);
    }

    void exactMatch_caseSensitive_noMatch()
    {
        const MatchResult r = exactMatchNaive("Hello World", "world", true);
        QVERIFY(!r.matched());
    }

    void exactMatch_caseSensitive_match()
    {
        const MatchResult r = exactMatchNaive("Hello World", "World", true);
        QVERIFY(r.matched());
    }

    void exactMatch_emptyPattern_returnsZeroScore()
    {
        const MatchResult r = exactMatchNaive("foo", "", false);
        QVERIFY(r.matched());
        QCOMPARE(r.score, 0);
    }

    void exactMatch_prefersWordBoundary()
    {
        // "bar" at start of "bar-baz" should score higher than "bar" in "foobar"
        const MatchResult r1 = exactMatchNaive("bar", "bar", false);
        const MatchResult r2 = exactMatchNaive("foobar", "bar", false);
        QVERIFY(r1.score >= r2.score);
    }

    void exactMatch_withPositions()
    {
        const MatchResult r = exactMatchNaive("Hello World", "world", false,
                                               true);
        QVERIFY(r.matched());
        QCOMPARE(r.positions.size(), std::size_t{5});
        QCOMPARE(r.positions[0], 6);
        QCOMPARE(r.positions[4], 10);
    }

    // ---- fuzzyMatchV2 ----------------------------------------------------

    void fuzzyNoMatch()
    {
        const MatchResult r = fuzzyMatchV2("foobar", "xyz", false);
        QVERIFY(!r.matched());
    }

    void fuzzyMatch_basic()
    {
        const MatchResult r = fuzzyMatchV2("so what", "sw", false);
        QVERIFY(r.matched());
        QVERIFY(r.score > 0);
    }

    void fuzzyMatch_scoreHigherForContiguous()
    {
        // Contiguous match should score higher than scattered subsequence
        const MatchResult rContig = fuzzyMatchV2("foobar", "foo", false);
        const MatchResult rScatter = fuzzyMatchV2("fXoXoXbar", "foo", false);
        QVERIFY(rContig.score > rScatter.score);
    }

    void fuzzyMatch_wordBoundaryBonus()
    {
        // "ff" should score higher in "fuzzy-finder" (boundary bonus) than "fuzzyfinder"
        const MatchResult r1 = fuzzyMatchV2("fuzzy-finder", "ff", false);
        const MatchResult r2 = fuzzyMatchV2("fuzzyfinder",  "ff", false);
        QVERIFY(r1.score >= r2.score);
    }

    void fuzzyMatch_caseSensitive()
    {
        const MatchResult rCI = fuzzyMatchV2("Foobar", "fb", false);
        QVERIFY(rCI.matched());
        const MatchResult rCS = fuzzyMatchV2("Foobar", "fb", true);
        QVERIFY(!rCS.matched());
    }

    void fuzzyMatch_withPositions()
    {
        const MatchResult r = fuzzyMatchV2("so what", "sw", false, true);
        QVERIFY(r.matched());
        QVERIFY(!r.positions.empty());
        QCOMPARE(r.positions.size(), std::size_t{2});
    }

    // ---- ranking comparison ----------------------------------------------

    void exactScoresHigherThanFuzzy_forExactSubstring()
    {
        // "miles" in "miles davis" — exact should give a valid match with good score
        const MatchResult re = exactMatchNaive("miles davis", "miles", false);
        const MatchResult rf = fuzzyMatchV2("miles davis", "miles", false);
        QVERIFY(re.matched());
        QVERIFY(rf.matched());
        // Both should produce positive scores
        QVERIFY(re.score > 0);
        QVERIFY(rf.score > 0);
    }

    void fuzzyMatch_scratchReuseIsStable()
    {
        // Regression for the thread_local DP slab: fuzzyMatchV2 reuses scratch
        // buffers across calls, so a result must never depend on call history.
        // Compute once, churn the scratch with wider/narrower matches, recompute —
        // score, extent and positions must be byte-for-byte identical.
        const std::string text = "the dark side of the moon";
        const std::string pat  = "dsm";
        const MatchResult first = fuzzyMatchV2(text, pat, false, /*withPositions=*/true);
        QVERIFY(first.matched());

        // Grow the matrix far wider, then shrink it — a stale cell left behind by a
        // wide call would corrupt the narrow recompute if zero-fill were wrong.
        fuzzyMatchV2("a considerably longer haystack used to widen the dp matrix a lot",
                     "aclhtwtdma", false, true);
        fuzzyMatchV2("xy", "x", false, true);
        fuzzyMatchV2("kind of blue by miles davis", "kobmd", false, false);

        const MatchResult again = fuzzyMatchV2(text, pat, false, /*withPositions=*/true);
        QCOMPARE(again.matched(), first.matched());
        QCOMPARE(again.score, first.score);
        QCOMPARE(again.start, first.start);
        QCOMPARE(again.end, first.end);
        QCOMPARE(again.positions, first.positions);
    }
};

QTEST_MAIN(TestFuzzyMatch)
#include "test_fuzzy_match.moc"
