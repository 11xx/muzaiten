#include "NativeTest.h"
#include "search/SearchQuery.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace Search;

class TestSearchQuery final {
public:
    NT_SUITE(TestSearchQuery)
        NT_CASE(emptyQuery)
        NT_CASE(whitespaceOnlyQuery)
        NT_CASE(singleFreeTerm)
        NT_CASE(twoFreeTermsAndedTogether)
        NT_CASE(negatedTerm)
        NT_CASE(prefixAnchor)
        NT_CASE(suffixAnchor)
        NT_CASE(forceExact)
        NT_CASE(boundaryTerm)
        NT_CASE(barJoinsAlternatives)
        NT_CASE(artistFieldToken)
        NT_CASE(albumFieldToken)
        NT_CASE(titleFieldToken)
        NT_CASE(extToken)
        NT_CASE(khzToken_ge)
        NT_CASE(khzToken_exact)
        NT_CASE(hzToken)
        NT_CASE(kbpsToken)
        NT_CASE(ratingToken)
        NT_CASE(yearToken)
        NT_CASE(durTokenMSS)
        NT_CASE(channelsToken)
        NT_CASE(mixedQuery)
        NT_CASE(fzfEscapedSpaces)
        NT_CASE(quotedFieldValuePhrase)
        NT_CASE(quotedValuesAcrossFields)
        NT_CASE(quotedValueCondensesWhitespaceAndFolds)
        NT_CASE(quotedValueEscapedQuote)
        NT_CASE(quoteFieldValueRoundTrips)
        NT_CASE(bareDurationDefaultsToGeAndRejectsOverflow)
        NT_CASE(sampleRateAcceptsFractionalKilohertz)
    NT_END_SUITE()

    void emptyQuery()
    {
        const SearchQuery q = SearchQuery::parse("");
        NT_VERIFY(q.isEmpty());
    }

    void whitespaceOnlyQuery()
    {
        const SearchQuery q = SearchQuery::parse("   ");
        NT_VERIFY(q.isEmpty());
    }

    void singleFreeTerm()
    {
        const SearchQuery q = SearchQuery::parse("miles");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::FreeText);
        NT_COMPARE(q.terms[0].text, std::string("miles"));
        NT_VERIFY(!q.terms[0].negate);
        NT_VERIFY(!q.terms[0].prefixAnchor);
        NT_VERIFY(!q.terms[0].suffixAnchor);
        NT_VERIFY(!q.terms[0].forceExact);
    }

    void twoFreeTermsAndedTogether()
    {
        const SearchQuery q = SearchQuery::parse("miles blue");
        NT_COMPARE(q.terms.size(), std::size_t{2});
        NT_COMPARE(q.terms[0].kind, TermKind::FreeText);
        NT_COMPARE(q.terms[0].text, std::string("miles"));
        NT_COMPARE(q.terms[1].kind, TermKind::FreeText);
        NT_COMPARE(q.terms[1].text, std::string("blue"));
    }

    void negatedTerm()
    {
        const SearchQuery q = SearchQuery::parse("!miles");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].negate);
        NT_COMPARE(q.terms[0].text, std::string("miles"));
    }

    void prefixAnchor()
    {
        const SearchQuery q = SearchQuery::parse("^miles");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].prefixAnchor);
    }

    void suffixAnchor()
    {
        const SearchQuery q = SearchQuery::parse("blue$");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].suffixAnchor);
    }

    void forceExact()
    {
        const SearchQuery q = SearchQuery::parse("'miles");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].forceExact);
    }

    // `'word'` is fzf's exact-boundary term; a quote on one end only, or a
    // pair with nothing inside, keeps its older meaning.
    void boundaryTerm()
    {
        SearchQuery q = SearchQuery::parse("'miles'");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].wordBoundary);
        NT_VERIFY(!q.terms[0].forceExact);
        NT_COMPARE(q.terms[0].text, std::string("miles"));

        q = SearchQuery::parse("!^'miles'$");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].wordBoundary && q.terms[0].negate);
        NT_VERIFY(q.terms[0].prefixAnchor && q.terms[0].suffixAnchor);
        NT_COMPARE(q.terms[0].text, std::string("miles"));

        q = SearchQuery::parse("'artist:\"miles davis\"'");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].wordBoundary);
        NT_COMPARE(q.terms[0].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[0].text, std::string("miles davis"));

        q = SearchQuery::parse("'a' '' miles' ''$");
        NT_COMPARE(q.terms.size(), std::size_t{4});
        NT_VERIFY(q.terms[0].wordBoundary);
        NT_COMPARE(q.terms[0].text, std::string("a"));
        NT_VERIFY(!q.terms[1].wordBoundary && q.terms[1].forceExact);
        NT_COMPARE(q.terms[1].text, std::string("'"));
        NT_VERIFY(!q.terms[2].wordBoundary);
        NT_COMPARE(q.terms[2].text, std::string("miles'"));
        NT_VERIFY(!q.terms[3].wordBoundary && q.terms[3].forceExact && q.terms[3].suffixAnchor);
    }

    // A lone `|` after a term joins the next term to its group, as in fzf: a
    // trailing bar does nothing, and a bar with no term before it, or right
    // after another bar, is literal text.
    void barJoinsAlternatives()
    {
        SearchQuery q = SearchQuery::parse("^core go$ | rb$ | py$");
        NT_COMPARE(q.terms.size(), std::size_t{4});
        NT_VERIFY(!q.terms[0].orWithPrevious);
        NT_VERIFY(!q.terms[1].orWithPrevious);
        NT_VERIFY(q.terms[2].orWithPrevious);
        NT_VERIFY(q.terms[3].orWithPrevious);
        NT_COMPARE(q.terms[3].text, std::string("py"));

        q = SearchQuery::parse("| a | | b |");
        NT_COMPARE(q.terms.size(), std::size_t{4});
        NT_COMPARE(q.terms[0].text, std::string("|"));
        NT_COMPARE(q.terms[1].text, std::string("a"));
        NT_VERIFY(!q.terms[1].orWithPrevious);
        NT_COMPARE(q.terms[2].text, std::string("|"));
        NT_VERIFY(q.terms[2].orWithPrevious);
        NT_COMPARE(q.terms[3].text, std::string("b"));
        NT_VERIFY(!q.terms[3].orWithPrevious);

        // A term that parses to nothing leaves the bar waiting for the next one.
        q = SearchQuery::parse("a | rating:x artist:b a|b \"|\"");
        NT_COMPARE(q.terms.size(), std::size_t{4});
        NT_VERIFY(q.terms[1].orWithPrevious);
        NT_COMPARE(q.terms[1].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[2].text, std::string("a|b"));
        NT_VERIFY(!q.terms[2].orWithPrevious);
        NT_COMPARE(q.terms[3].text, std::string("|"));
        NT_VERIFY(!q.terms[3].orWithPrevious);
    }

    void artistFieldToken()
    {
        const SearchQuery q = SearchQuery::parse("artist:davis");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[0].text, std::string("davis"));
    }

    void albumFieldToken()
    {
        const SearchQuery q = SearchQuery::parse("album:blue");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::AlbumText);
        NT_COMPARE(q.terms[0].text, std::string("blue"));
    }

    void titleFieldToken()
    {
        const SearchQuery q = SearchQuery::parse("title:what");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::TitleText);
        NT_COMPARE(q.terms[0].text, std::string("what"));
    }

    void extToken()
    {
        const SearchQuery q = SearchQuery::parse("ext:flac");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::Extension);
        NT_COMPARE(q.terms[0].text, std::string("flac"));
    }

    void khzToken_ge()
    {
        const SearchQuery q = SearchQuery::parse("khz:>=96");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        NT_COMPARE(q.terms[0].op, CompareOp::Ge);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{96000});
    }

    void khzToken_exact()
    {
        const SearchQuery q = SearchQuery::parse("khz:=44");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        NT_COMPARE(q.terms[0].op, CompareOp::Eq);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{44000});
    }

    void hzToken()
    {
        const SearchQuery q = SearchQuery::parse("hz:>=96000");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::SampleRateHz);
        NT_COMPARE(q.terms[0].op, CompareOp::Ge);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{96000});
    }

    void kbpsToken()
    {
        const SearchQuery q = SearchQuery::parse("kbps:>320");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::BitrateKbps);
        NT_COMPARE(q.terms[0].op, CompareOp::Gt);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{320});
    }

    void ratingToken()
    {
        const SearchQuery q = SearchQuery::parse("rating:>=80");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::Rating);
        NT_COMPARE(q.terms[0].op, CompareOp::Ge);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{80});
    }

    void yearToken()
    {
        const SearchQuery q = SearchQuery::parse("year:>=2000");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::Year);
        NT_COMPARE(q.terms[0].op, CompareOp::Ge);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{2000});
    }

    void durTokenMSS()
    {
        const SearchQuery q = SearchQuery::parse("dur:>3:30");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::DurationMs);
        NT_COMPARE(q.terms[0].op, CompareOp::Gt);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{(3 * 60 + 30) * 1000});
    }

    void channelsToken()
    {
        const SearchQuery q = SearchQuery::parse("ch:2");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::Channels);
        NT_COMPARE(q.terms[0].numericValue, std::int64_t{2});
    }

    void mixedQuery()
    {
        const SearchQuery q = SearchQuery::parse("miles artist:davis ext:flac rating:>=80");
        NT_COMPARE(q.terms.size(), std::size_t{4});
        NT_COMPARE(q.terms[0].kind, TermKind::FreeText);
        NT_COMPARE(q.terms[1].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[2].kind, TermKind::Extension);
        NT_COMPARE(q.terms[3].kind, TermKind::Rating);
    }

    void fzfEscapedSpaces()
    {
        SearchQuery q = SearchQuery::parse("'rock\\ roll'");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::FreeText);
        NT_VERIFY(q.terms[0].wordBoundary);
        NT_VERIFY(!q.terms[0].forceExact);
        NT_COMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("^'rock\\ roll'$");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].wordBoundary && q.terms[0].prefixAnchor && q.terms[0].suffixAnchor);
        NT_COMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("!'rock\\ roll'");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].negate && q.terms[0].wordBoundary);
        NT_COMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("rock\\ roll");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(!q.terms[0].wordBoundary && !q.terms[0].forceExact);
        NT_COMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("'rock\\ roll");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_VERIFY(q.terms[0].forceExact && !q.terms[0].wordBoundary);
        NT_COMPARE(q.terms[0].text, std::string("rock roll"));

        q = SearchQuery::parse("artist:miles\\ davis 'artist:miles\\ davis'");
        NT_COMPARE(q.terms.size(), std::size_t{2});
        NT_COMPARE(q.terms[0].kind, TermKind::ArtistText);
        NT_VERIFY(!q.terms[0].wordBoundary);
        NT_COMPARE(q.terms[0].text, std::string("miles davis"));
        NT_COMPARE(q.terms[1].kind, TermKind::ArtistText);
        NT_VERIFY(q.terms[1].wordBoundary);
        NT_COMPARE(q.terms[1].text, std::string("miles davis"));

        // Matches fzf: only `\ ` escapes a space; a preceding backslash stays literal.
        q = SearchQuery::parse("rock\\\\ roll a\\ \\ b");
        NT_COMPARE(q.terms.size(), std::size_t{2});
        NT_COMPARE(q.terms[0].text, std::string("rock\\ roll"));
        NT_COMPARE(q.terms[1].text, std::string("a  b"));

        q = SearchQuery::parse("'rock\\ roll' | jazz");
        NT_COMPARE(q.terms.size(), std::size_t{2});
        NT_VERIFY(q.terms[0].wordBoundary);
        NT_COMPARE(q.terms[0].text, std::string("rock roll"));
        NT_VERIFY(q.terms[1].orWithPrevious);
        NT_COMPARE(q.terms[1].text, std::string("jazz"));
    }

    void quotedFieldValuePhrase()
    {
        // artist:"the beatles" -> ONE artist term holding the whole phrase (space
        // kept), not two AND-ed words.
        const SearchQuery q = SearchQuery::parse("artist:\"the beatles\"");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[0].text, std::string("the beatles"));
    }

    void quotedValuesAcrossFields()
    {
        const SearchQuery q = SearchQuery::parse("artist:\"suni clay\" title:\"my hood\"");
        NT_COMPARE(q.terms.size(), std::size_t{2});
        NT_COMPARE(q.terms[0].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[0].text, std::string("suni clay"));
        NT_COMPARE(q.terms[1].kind, TermKind::TitleText);
        NT_COMPARE(q.terms[1].text, std::string("my hood"));
    }

    void quotedValueCondensesWhitespaceAndFolds()
    {
        // Internal whitespace condenses to single spaces; folding still applies.
        const SearchQuery q = SearchQuery::parse("artist:\"  Beyonc\xC3\xA9   Knowles \"");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].text, std::string("beyonce knowles"));
    }

    void quotedValueEscapedQuote()
    {
        // A literal double quote inside the value via \".
        const SearchQuery q = SearchQuery::parse("title:\"say \\\"hi\\\"\"");
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::TitleText);
        NT_COMPARE(q.terms[0].text, std::string("say \"hi\""));
    }

    void quoteFieldValueRoundTrips()
    {
        // quoteFieldValue() builds a value that parses back to the same phrase.
        const std::string built = "artist:" + quoteFieldValue("suni clay");
        const SearchQuery q = SearchQuery::parse(built);
        NT_COMPARE(q.terms.size(), std::size_t{1});
        NT_COMPARE(q.terms[0].kind, TermKind::ArtistText);
        NT_COMPARE(q.terms[0].text, std::string("suni clay"));
    }

    void bareDurationDefaultsToGeAndRejectsOverflow()
    {
        const SearchQuery bare = SearchQuery::parse("dur:3:30");
        NT_COMPARE(bare.terms.size(), std::size_t{1});
        NT_COMPARE(bare.terms[0].kind, TermKind::DurationMs);
        NT_COMPARE(bare.terms[0].op, CompareOp::Ge);
        NT_COMPARE(bare.terms[0].numericValue, std::int64_t{210000});

        NT_VERIFY(SearchQuery::parse("dur:-5").terms.empty());
        NT_VERIFY(SearchQuery::parse("dur:9999999999999999:00").terms.empty());
        NT_VERIFY(SearchQuery::parse("khz:99999999999999999").terms.empty());
    }

    void sampleRateAcceptsFractionalKilohertz()
    {
        // Rates are shown as "44.1 kHz", so that is how they are typed.
        const auto rate = [](std::string_view query) {
            const SearchQuery q = SearchQuery::parse(query);
            return q.terms.size() == 1 && q.terms[0].kind == TermKind::SampleRateHz
                ? q.terms[0].numericValue : std::int64_t{-1};
        };
        NT_COMPARE(rate("khz:44.1"), std::int64_t{44100});
        NT_COMPARE(rate("sr:=88.2"), std::int64_t{88200});
        NT_COMPARE(rate("khz:>=22.05"), std::int64_t{22050});
        NT_COMPARE(rate("khz:11.025"), std::int64_t{11025});
        NT_COMPARE(rate("khz:96"), std::int64_t{96000});
        NT_COMPARE(SearchQuery::parse("khz:=44.1").terms.at(0).op, CompareOp::Eq);

        for (const std::string_view invalid : {"khz:44.", "khz:.1", "khz:44.1000", "khz:44.x", "khz:44.1.0", "khz:-1"})
            NT_VERIFY2(SearchQuery::parse(invalid).terms.empty(), std::string(invalid));
    }
};

NT_MAIN(TestSearchQuery)
