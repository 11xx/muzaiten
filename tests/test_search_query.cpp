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
        const SearchQuery q = SearchQuery::parse(QStringLiteral(""));
        QVERIFY(q.isEmpty());
    }

    void whitespaceOnlyQuery()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("   "));
        QVERIFY(q.isEmpty());
    }

    void singleFreeTerm()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("miles"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles"));
        QVERIFY(!q.terms[0].negate);
        QVERIFY(!q.terms[0].prefixAnchor);
        QVERIFY(!q.terms[0].suffixAnchor);
        QVERIFY(!q.terms[0].forceExact);
    }

    void twoFreeTermsAndedTogether()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("miles blue"));
        QCOMPARE(q.terms.size(), 2);
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles"));
        QCOMPARE(q.terms[1].kind, TermKind::FreeText);
        QCOMPARE(q.terms[1].text, QStringLiteral("blue"));
    }

    void negatedTerm()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("!miles"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].negate);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles"));
    }

    void prefixAnchor()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("^miles"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].prefixAnchor);
    }

    void suffixAnchor()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("blue$"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].suffixAnchor);
    }

    void forceExact()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("'miles"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].forceExact);
    }

    // `'word'` is fzf's exact-boundary term; a quote on one end only, or a
    // pair with nothing inside, keeps its older meaning.
    void boundaryTerm()
    {
        SearchQuery q = SearchQuery::parse(QStringLiteral("'miles'"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].wordBoundary);
        QVERIFY(!q.terms[0].forceExact);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles"));

        q = SearchQuery::parse(QStringLiteral("!^'miles'$"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].wordBoundary && q.terms[0].negate);
        QVERIFY(q.terms[0].prefixAnchor && q.terms[0].suffixAnchor);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles"));

        q = SearchQuery::parse(QStringLiteral("'artist:\"miles davis\"'"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles davis"));

        q = SearchQuery::parse(QStringLiteral("'a' '' miles' ''$"));
        QCOMPARE(q.terms.size(), 4);
        QVERIFY(q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, QStringLiteral("a"));
        QVERIFY(!q.terms[1].wordBoundary && q.terms[1].forceExact);
        QCOMPARE(q.terms[1].text, QStringLiteral("'"));
        QVERIFY(!q.terms[2].wordBoundary);
        QCOMPARE(q.terms[2].text, QStringLiteral("miles'"));
        QVERIFY(!q.terms[3].wordBoundary && q.terms[3].forceExact && q.terms[3].suffixAnchor);
    }

    // A lone `|` after a term joins the next term to its group, as in fzf: a
    // trailing bar does nothing, and a bar with no term before it, or right
    // after another bar, is literal text.
    void barJoinsAlternatives()
    {
        SearchQuery q = SearchQuery::parse(QStringLiteral("^core go$ | rb$ | py$"));
        QCOMPARE(q.terms.size(), 4);
        QVERIFY(!q.terms[0].orWithPrevious);
        QVERIFY(!q.terms[1].orWithPrevious);
        QVERIFY(q.terms[2].orWithPrevious);
        QVERIFY(q.terms[3].orWithPrevious);
        QCOMPARE(q.terms[3].text, QStringLiteral("py"));

        q = SearchQuery::parse(QStringLiteral("| a | | b |"));
        QCOMPARE(q.terms.size(), 4);
        QCOMPARE(q.terms[0].text, QStringLiteral("|"));
        QCOMPARE(q.terms[1].text, QStringLiteral("a"));
        QVERIFY(!q.terms[1].orWithPrevious);
        QCOMPARE(q.terms[2].text, QStringLiteral("|"));
        QVERIFY(q.terms[2].orWithPrevious);
        QCOMPARE(q.terms[3].text, QStringLiteral("b"));
        QVERIFY(!q.terms[3].orWithPrevious);

        // A term that parses to nothing leaves the bar waiting for the next one.
        q = SearchQuery::parse(QStringLiteral("a | rating:x artist:b a|b \"|\""));
        QCOMPARE(q.terms.size(), 4);
        QVERIFY(q.terms[1].orWithPrevious);
        QCOMPARE(q.terms[1].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[2].text, QStringLiteral("a|b"));
        QVERIFY(!q.terms[2].orWithPrevious);
        QCOMPARE(q.terms[3].text, QStringLiteral("|"));
        QVERIFY(!q.terms[3].orWithPrevious);
    }

    void artistFieldToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("artist:davis"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, QStringLiteral("davis"));
    }

    void albumFieldToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("album:blue"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::AlbumText);
        QCOMPARE(q.terms[0].text, QStringLiteral("blue"));
    }

    void titleFieldToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("title:what"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::TitleText);
        QCOMPARE(q.terms[0].text, QStringLiteral("what"));
    }

    void extToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("ext:flac"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::Extension);
        QCOMPARE(q.terms[0].text, QStringLiteral("flac"));
    }

    void khzToken_ge()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("khz:>=96"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, 96000LL);
    }

    void khzToken_exact()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("khz:=44"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        QCOMPARE(q.terms[0].op, CompareOp::Eq);
        QCOMPARE(q.terms[0].numericValue, 44000LL);
    }

    void hzToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("hz:>=96000"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, 96000LL);
    }

    void kbpsToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("kbps:>320"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::BitrateKbps);
        QCOMPARE(q.terms[0].op, CompareOp::Gt);
        QCOMPARE(q.terms[0].numericValue, 320LL);
    }

    void ratingToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("rating:>=80"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::Rating);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, 80LL);
    }

    void yearToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("year:>=2000"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::Year);
        QCOMPARE(q.terms[0].op, CompareOp::Ge);
        QCOMPARE(q.terms[0].numericValue, 2000LL);
    }

    void durTokenMSS()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("dur:>3:30"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::DurationMs);
        QCOMPARE(q.terms[0].op, CompareOp::Gt);
        QCOMPARE(q.terms[0].numericValue, (3 * 60 + 30) * 1000LL);
    }

    void channelsToken()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("ch:2"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::Channels);
        QCOMPARE(q.terms[0].numericValue, 2LL);
    }

    void mixedQuery()
    {
        const SearchQuery q = SearchQuery::parse(QStringLiteral("miles artist:davis ext:flac rating:>=80"));
        QCOMPARE(q.terms.size(), 4);
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QCOMPARE(q.terms[1].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[2].kind, TermKind::Extension);
        QCOMPARE(q.terms[3].kind, TermKind::Rating);
    }

    void fzfEscapedSpaces()
    {
        SearchQuery q = SearchQuery::parse(QStringLiteral("'rock\\ roll'"));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::FreeText);
        QVERIFY(q.terms[0].wordBoundary);
        QVERIFY(!q.terms[0].forceExact);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock roll"));

        q = SearchQuery::parse(QStringLiteral("^'rock\\ roll'$"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].wordBoundary && q.terms[0].prefixAnchor && q.terms[0].suffixAnchor);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock roll"));

        q = SearchQuery::parse(QStringLiteral("!'rock\\ roll'"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].negate && q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock roll"));

        q = SearchQuery::parse(QStringLiteral("rock\\ roll"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(!q.terms[0].wordBoundary && !q.terms[0].forceExact);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock roll"));

        q = SearchQuery::parse(QStringLiteral("'rock\\ roll"));
        QCOMPARE(q.terms.size(), 1);
        QVERIFY(q.terms[0].forceExact && !q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock roll"));

        q = SearchQuery::parse(QStringLiteral("artist:miles\\ davis 'artist:miles\\ davis'"));
        QCOMPARE(q.terms.size(), 2);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QVERIFY(!q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, QStringLiteral("miles davis"));
        QCOMPARE(q.terms[1].kind, TermKind::ArtistText);
        QVERIFY(q.terms[1].wordBoundary);
        QCOMPARE(q.terms[1].text, QStringLiteral("miles davis"));

        // Matches fzf: only `\ ` escapes a space; a preceding backslash stays literal.
        q = SearchQuery::parse(QStringLiteral("rock\\\\ roll a\\ \\ b"));
        QCOMPARE(q.terms.size(), 2);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock\\ roll"));
        QCOMPARE(q.terms[1].text, QStringLiteral("a  b"));

        q = SearchQuery::parse(QStringLiteral("'rock\\ roll' | jazz"));
        QCOMPARE(q.terms.size(), 2);
        QVERIFY(q.terms[0].wordBoundary);
        QCOMPARE(q.terms[0].text, QStringLiteral("rock roll"));
        QVERIFY(q.terms[1].orWithPrevious);
        QCOMPARE(q.terms[1].text, QStringLiteral("jazz"));
    }

    void quotedFieldValuePhrase()
    {
        // artist:"the beatles" → ONE artist term holding the whole phrase (space
        // kept), not two AND-ed words.
        const SearchQuery q = SearchQuery::parse(QStringLiteral("artist:\"the beatles\""));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, QStringLiteral("the beatles"));
    }

    void quotedValuesAcrossFields()
    {
        const SearchQuery q = SearchQuery::parse(
            QStringLiteral("artist:\"suni clay\" title:\"my hood\""));
        QCOMPARE(q.terms.size(), 2);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, QStringLiteral("suni clay"));
        QCOMPARE(q.terms[1].kind, TermKind::TitleText);
        QCOMPARE(q.terms[1].text, QStringLiteral("my hood"));
    }

    void quotedValueCondensesWhitespaceAndFolds()
    {
        // Internal whitespace condenses to single spaces; folding still applies.
        const SearchQuery q = SearchQuery::parse(QStringLiteral("artist:\"  Beyoncé   Knowles \""));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].text, QStringLiteral("beyonce knowles"));
    }

    void quotedValueEscapedQuote()
    {
        // A literal double quote inside the value via \".
        const SearchQuery q = SearchQuery::parse(QStringLiteral("title:\"say \\\"hi\\\"\""));
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::TitleText);
        QCOMPARE(q.terms[0].text, QStringLiteral("say \"hi\""));
    }

    void quoteFieldValueRoundTrips()
    {
        // quoteFieldValue() builds a value that parses back to the same phrase.
        const QString built = QStringLiteral("artist:%1").arg(quoteFieldValue(QStringLiteral("suni clay")));
        const SearchQuery q = SearchQuery::parse(built);
        QCOMPARE(q.terms.size(), 1);
        QCOMPARE(q.terms[0].kind, TermKind::ArtistText);
        QCOMPARE(q.terms[0].text, QStringLiteral("suni clay"));
    }

    void bareDurationDefaultsToGeAndRejectsOverflow()
    {
        const SearchQuery bare = SearchQuery::parse(QStringLiteral("dur:3:30"));
        QCOMPARE(bare.terms.size(), 1);
        QCOMPARE(bare.terms[0].kind, TermKind::DurationMs);
        QCOMPARE(bare.terms[0].op, CompareOp::Ge);
        QCOMPARE(bare.terms[0].numericValue, 210000LL);

        QVERIFY(SearchQuery::parse(QStringLiteral("dur:-5")).terms.isEmpty());
        QVERIFY(SearchQuery::parse(QStringLiteral("dur:9999999999999999:00")).terms.isEmpty());
        QVERIFY(SearchQuery::parse(QStringLiteral("khz:99999999999999999")).terms.isEmpty());
    }
};

QTEST_MAIN(TestSearchQuery)
#include "test_search_query.moc"
