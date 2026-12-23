#include <QTest>
#include <QString>
#include <QVector>

#include "search/SearchQuery.h"

using namespace Search;

class TestSearchQuery : public QObject {
    Q_OBJECT

private slots:
    void emptyQuery()
    {
        const SearchQuery q = SearchQuery::parse("");
        QVERIFY(q.isEmpty());
    }

    void whitespaceOnlyQuery()
    {
        const SearchQuery q = SearchQuery::parse("   ");
        QVERIFY(q.isEmpty());
    }

    void singleFreeTerm()
    {
        const SearchQuery q = SearchQuery::parse("miles");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QCOMPARE(q.terms[0].text, std::string("miles"));
        QVERIFY(!q.terms[0].negate);
        QVERIFY(!q.terms[0].prefixAnchor);
        QVERIFY(!q.terms[0].suffixAnchor);
        QVERIFY(!q.terms[0].forceExact);
    }

    void twoFreeTermsAndedTogether()
    {
        const SearchQuery q = SearchQuery::parse("miles blue");
        QCOMPARE(q.terms.size(), std::size_t{2});
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QCOMPARE(q.terms[0].text, std::string("miles"));
        QCOMPARE(q.terms[1].kind, TermKind::FreeText);
        QCOMPARE(q.terms[1].text, std::string("blue"));
    }

    void negatedTerm()
    {
        const SearchQuery q = SearchQuery::parse("!miles");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].negate);
        QCOMPARE(q.terms[0].text, std::string("miles"));
    }

    void prefixAnchor()
    {
        const SearchQuery q = SearchQuery::parse("^miles");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].prefixAnchor);
    }

    void suffixAnchor()
    {
        const SearchQuery q = SearchQuery::parse("blue$");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].suffixAnchor);
    }

    void forceExact()
    {
        const SearchQuery q = SearchQuery::parse("'miles");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].forceExact);
    }

    // `'word'` is fzf's exact-boundary term; a quote on one end only, or a
    // pair with nothing inside, keeps its older meaning.
    void boundaryTerm()
    {
        SearchQuery q = SearchQuery::parse("'miles'");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].wordBoundary);
        QVERIFY(!q.terms[0].forceExact);
        QCOMPARE(q.terms[0].text, std::string("miles"));

        q = SearchQuery::parse("!^'miles'$");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].wordBoundary && q.terms[0].negate);
        QVERIFY(q.terms[0].prefixAnchor && q.terms[0].suffixAnchor);
        QCOMPARE(q.terms[0].text, std::string("miles"));

        q = SearchQuery::parse("'artist:\"miles davis\"'");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, std::string("miles davis"));

        q = SearchQuery::parse("'a' '' miles' ''$");
        QCOMPARE(q.terms.size(), std::size_t{4});
        QVERIFY(q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, std::string("a"));
        QVERIFY(!q.terms[1].wordBoundary && q.terms[1].forceExact);
        QCOMPARE(q.terms[1].text, std::string("'"));
        QVERIFY(!q.terms[2].wordBoundary);
        QCOMPARE(q.terms[2].text, std::string("miles'"));
        QVERIFY(!q.terms[3].wordBoundary && q.terms[3].forceExact && q.terms[3].suffixAnchor);
    }

    // A lone `|` after a term joins the next term to its group, as in fzf: a
    // trailing bar does nothing, and a bar with no term before it, or right
    // after another bar, is literal text.
    void barJoinsAlternatives()
    {
        SearchQuery q = SearchQuery::parse("^core go$ | rb$ | py$");
        QCOMPARE(q.terms.size(), std::size_t{4});
        QVERIFY(!q.terms[0].orWithPrevious);
        QVERIFY(!q.terms[1].orWithPrevious);
        QVERIFY(q.terms[2].orWithPrevious);
        QVERIFY(q.terms[3].orWithPrevious);
        QCOMPARE(q.terms[3].text, std::string("py"));

        q = SearchQuery::parse("| a | | b |");
        QCOMPARE(q.terms.size(), std::size_t{4});
        QCOMPARE(q.terms[0].text, std::string("|"));
        QCOMPARE(q.terms[1].text, std::string("a"));
        QVERIFY(!q.terms[1].orWithPrevious);
        QCOMPARE(q.terms[2].text, std::string("|"));
        QVERIFY(q.terms[2].orWithPrevious);
        QCOMPARE(q.terms[3].text, std::string("b"));
        QVERIFY(!q.terms[3].orWithPrevious);

        // A term that parses to nothing leaves the bar waiting for the next one.
        q = SearchQuery::parse("a | rating:x artist:b a|b \"|\"");
        QCOMPARE(q.terms.size(), std::size_t{4});
        QVERIFY(q.terms[1].orWithPrevious);
        QCOMPARE(q.terms[1].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[2].text, std::string("a|b"));
        QVERIFY(!q.terms[2].orWithPrevious);
        QCOMPARE(q.terms[3].text, std::string("|"));
        QVERIFY(!q.terms[3].orWithPrevious);
    }

    void artistFieldToken()
    {
        const SearchQuery q = SearchQuery::parse("artist:davis");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, std::string("davis"));
    }

    void albumFieldToken()
    {
        const SearchQuery q = SearchQuery::parse("album:blue");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::AlbumText);
        QCOMPARE(q.terms[0].text, std::string("blue"));
    }

    void titleFieldToken()
    {
        const SearchQuery q = SearchQuery::parse("title:what");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::TitleText);
        QCOMPARE(q.terms[0].text, std::string("what"));
    }

    void extToken()
    {
        const SearchQuery q = SearchQuery::parse("ext:flac");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::Extension);
        QCOMPARE(q.terms[0].text, std::string("flac"));
    }

    void khzToken_ge()
    {
        const SearchQuery q = SearchQuery::parse("khz:>=96");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{96000});
    }

    void khzToken_exact()
    {
        const SearchQuery q = SearchQuery::parse("khz:=44");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        QCOMPARE(q.terms[0].op, CompareOp::Eq);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{44000});
    }

    void hzToken()
    {
        const SearchQuery q = SearchQuery::parse("hz:>=96000");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{96000});
    }

    void kbpsToken()
    {
        const SearchQuery q = SearchQuery::parse("kbps:>320");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::BitrateKbps);
        QCOMPARE(q.terms[0].op, CompareOp::Gt);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{320});
    }

    void ratingToken()
    {
        const SearchQuery q = SearchQuery::parse("rating:>=80");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::Rating);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{80});
    }

    void yearToken()
    {
        const SearchQuery q = SearchQuery::parse("year:>=2000");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::Year);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{2000});
    }

    void durTokenMSS()
    {
        const SearchQuery q = SearchQuery::parse("dur:>3:30");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::DurationMs);
        QCOMPARE(q.terms[0].op, CompareOp::Gt);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{(3 * 60 + 30) * 1000});
    }

    void channelsToken()
    {
        const SearchQuery q = SearchQuery::parse("ch:2");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::Channels);
        QCOMPARE(q.terms[0].numericValue, std::int64_t{2});
    }

    void mixedQuery()
    {
        const SearchQuery q = SearchQuery::parse("miles artist:davis ext:flac rating:>=80");
        QCOMPARE(q.terms.size(), std::size_t{4});
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QCOMPARE(q.terms[1].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[2].kind, TermKind::Extension);
        QCOMPARE(q.terms[3].kind, TermKind::Rating);
    }

    void fzfEscapedSpaces()
    {
        SearchQuery q = SearchQuery::parse("'rock\\ roll'");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QVERIFY(q.terms[0].wordBoundary);
        QVERIFY(!q.terms[0].forceExact);
        QCOMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("^'rock\\ roll'$");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].wordBoundary && q.terms[0].prefixAnchor && q.terms[0].suffixAnchor);
        QCOMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("!'rock\\ roll'");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].negate && q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("rock\\ roll");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(!q.terms[0].wordBoundary && !q.terms[0].forceExact);
        QCOMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("'rock\\ roll");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QVERIFY(q.terms[0].forceExact && !q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("artist:miles\\ davis 'artist:miles\\ davis'");
        QCOMPARE(q.terms.size(), std::size_t{2});
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QVERIFY(!q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, std::string("miles davis"));
        QCOMPARE(q.terms[1].kind, TermKind::ArtistText);
        QVERIFY(q.terms[1].wordBoundary);
        QCOMPARE(q.terms[1].text, std::string("miles davis"));

        // Matches fzf: only `\ ` escapes a space; a preceding backslash stays literal.
        q = SearchQuery::parse("rock\\\\ roll a\\ \\ b");
        QCOMPARE(q.terms.size(), std::size_t{2});
        QCOMPARE(q.terms[0].text, std::string("rock\\ roll"));
        QCOMPARE(q.terms[1].text, std::string("a  b"));

        q = SearchQuery::parse("'rock\\ roll' | jazz");
        QCOMPARE(q.terms.size(), std::size_t{2});
        QVERIFY(q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, std::string("rock roll"));
        QVERIFY(q.terms[1].orWithPrevious);
        QCOMPARE(q.terms[1].text, std::string("jazz"));
    }

    void quotedFieldValuePhrase()
    {
        // artist:"the beatles" → ONE artist term holding the whole phrase (space
        // kept), not two AND-ed words.
        const SearchQuery q = SearchQuery::parse("artist:\"the beatles\"");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, std::string("the beatles"));
    }

    void quotedValuesAcrossFields()
    {
        const SearchQuery q = SearchQuery::parse("artist:\"suni clay\" title:\"my hood\"");
        QCOMPARE(q.terms.size(), std::size_t{2});
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, std::string("suni clay"));
        QCOMPARE(q.terms[1].kind, TermKind::TitleText);
        QCOMPARE(q.terms[1].text, std::string("my hood"));
    }

    void quotedValueCondensesWhitespaceAndFolds()
    {
        // Internal whitespace condenses to single spaces; folding still applies.
        const SearchQuery q = SearchQuery::parse("artist:\"  Beyonc\xC3\xA9   Knowles \"");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].text, std::string("beyonce knowles"));
    }

    void quotedValueEscapedQuote()
    {
        // A literal double quote inside the value via \".
        const SearchQuery q = SearchQuery::parse("title:\"say \\\"hi\\\"\"");
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::TitleText);
        QCOMPARE(q.terms[0].text, std::string("say \"hi\""));
    }

    void quoteFieldValueRoundTrips()
    {
        // quoteFieldValue() builds a value that parses back to the same phrase.
        const std::string built = "artist:" + quoteFieldValue("suni clay");
        const SearchQuery q = SearchQuery::parse(built);
        QCOMPARE(q.terms.size(), std::size_t{1});
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, std::string("suni clay"));
    }

    void bareDurationDefaultsToGeAndRejectsOverflow()
    {
        const SearchQuery bare = SearchQuery::parse("dur:3:30");
        QCOMPARE(bare.terms.size(), std::size_t{1});
        QCOMPARE(bare.terms[0].kind, TermKind::DurationMs);
        QCOMPARE(bare.terms[0].op, CompareOp::Ge);
        QCOMPARE(bare.terms[0].numericValue, std::int64_t{210000});

        QVERIFY(SearchQuery::parse("dur:-5").terms.empty());
        QVERIFY(SearchQuery::parse("dur:9999999999999999:00").terms.empty());
        QVERIFY(SearchQuery::parse("khz:99999999999999999").terms.empty());
    }
};

QTEST_MAIN(TestSearchQuery)
#include "test_search_query.moc"
