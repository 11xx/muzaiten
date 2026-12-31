#include "NativeTest.h"
#include "native/Utf8.h"
#include "search/Exclusion.h"
#include "search/NarrowingCache.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Search;

namespace {

SearchRecord rec(std::string_view title, std::string_view path)
{
    SearchRecord r;
    r.title = std::string(title);
    r.path = std::string(path);
    const auto slash = path.rfind('/');
    r.filename = std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
    r.normTitle = muzaiten::native::toLowerUnicode(title);
    r.normPath = muzaiten::native::toLowerUnicode(path);
    r.normFilename = muzaiten::native::toLowerUnicode(r.filename);
    return r;
}

SearchRecord foldedRec(std::string_view title, std::string_view path)
{
    SearchRecord r = rec(title, path);
    foldRecordNorms(r);
    return r;
}

} // namespace

class TestExclusion final {
public:
    NT_SUITE(TestExclusion)
        NT_CASE(substringFromBareWord)
        NT_CASE(surroundedGlobIsSubstring)
        NT_CASE(suffixGlob)
        NT_CASE(prefixGlob)
        NT_CASE(prefixAndSuffixGlobsApplyToEachFoldedForm)
        NT_CASE(interiorWildcardsMatchOneFoldedFormAtATime)
        NT_CASE(interiorWildcardUsesRegex)
        NT_CASE(accentedGlobLiteralsUseQueryFolding)
        NT_CASE(hanGlobLiteralsUseQueryFolding)
        NT_CASE(questionWildcardStillMatchesFoldedText)
        NT_CASE(emptyFoldedLiteralRunDoesNotBecomeAWildcard)
        NT_CASE(foldedWildcardLookalikesRemainLiteral)
        NT_CASE(asciiGlobMatchingRemainsCaseInsensitive)
        NT_CASE(repeatedStarsActLikeOne)
        NT_CASE(pathScopeDoesNotMatchTitle)
        NT_CASE(anyFieldScopeMatchesTitle)
        NT_CASE(matchAppliesExclusionsAndLowersTotal)
        NT_CASE(hiddenMatchesFollowTheQueryAndCountEachRecordOnce)
        NT_CASE(hiddenCountIsNotLimitedByDisplayedResults)
        NT_CASE(narrowingRetainsHiddenCandidates)
    NT_END_SUITE()

    void substringFromBareWord()
    {
        ExcludeMatcher m({"podcast", ExcludeScope::Path});
        NT_VERIFY(m.isValid());
        NT_VERIFY(m.matches(rec("Ep 1", "/gak/Podcasts/ep1.mp3")));
        NT_VERIFY(!m.matches(rec("Song", "/gak/Music/song.flac")));
    }

    void surroundedGlobIsSubstring()
    {
        ExcludeMatcher m({"*/Podcasts/*", ExcludeScope::Path});
        NT_VERIFY(m.matches(rec("x", "/gak/Podcasts/a.mp3")));
        NT_VERIFY(!m.matches(rec("x", "/gak/Music/a.mp3")));
    }

    void suffixGlob()
    {
        ExcludeMatcher m({"*.m4b", ExcludeScope::Path});
        NT_VERIFY(m.matches(rec("Book", "/gak/audiobooks/b.m4b")));
        NT_VERIFY(!m.matches(rec("Song", "/gak/m/s.flac")));
    }

    void prefixGlob()
    {
        ExcludeMatcher m({"/mnt/temp*", ExcludeScope::Path});
        NT_VERIFY(m.matches(rec("x", "/mnt/temp/a.flac")));
        NT_VERIFY(!m.matches(rec("x", "/mnt/music/a.flac")));
    }

    void prefixAndSuffixGlobsApplyToEachFoldedForm()
    {
        SearchRecord r = rec("The Wall", "/m/a.flac");
        r.titleSort = "Wall, The";
        foldRecordNorms(r);

        NT_VERIFY(ExcludeMatcher({"wall*", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(ExcludeMatcher({"*wall", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(!ExcludeMatcher({"*floyd", ExcludeScope::AnyField}).matches(r));
    }

    void interiorWildcardsMatchOneFoldedFormAtATime()
    {
        // Müller folds to muller, mueller and miller; no single form matches
        // r*m or r?m, only a span across two of them would.
        SearchRecord r = rec("Müller", "/m/a.flac");
        foldRecordNorms(r);
        NT_VERIFY(!ExcludeMatcher({"r*m", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(!ExcludeMatcher({"er?mi", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(ExcludeMatcher({"mi*er", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(ExcludeMatcher({"mue?ler", ExcludeScope::AnyField}).matches(r));
    }

    void interiorWildcardUsesRegex()
    {
        ExcludeMatcher m({"live*2003", ExcludeScope::AnyField});
        NT_VERIFY(m.isValid());
        NT_VERIFY(m.matches(rec("Live in London 2003", "/m/a.flac")));
        NT_VERIFY(!m.matches(rec("Studio 2003", "/m/a.flac")));
    }

    void accentedGlobLiteralsUseQueryFolding()
    {
        const SearchRecord r = foldedRec("Café Society", "/m/a.flac");
        NT_VERIFY(ExcludeMatcher({"*caf\xC3\xA9*", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(ExcludeMatcher({"caf\xC3\xA9*", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(ExcludeMatcher({"CAF\xC3\x89*", ExcludeScope::AnyField}).matches(r));
    }

    void hanGlobLiteralsUseQueryFolding()
    {
        const SearchRecord r = foldedRec("東京", "/m/a.flac");
        NT_VERIFY(ExcludeMatcher({"*\xE6\x9D\xB1\xE4\xBA\xAC*", ExcludeScope::AnyField}).matches(r));
    }

    void questionWildcardStillMatchesFoldedText()
    {
        const SearchRecord r = foldedRec("Café", "/m/a.flac");
        NT_VERIFY(ExcludeMatcher({"caf?", ExcludeScope::AnyField}).matches(r));
    }

    void emptyFoldedLiteralRunDoesNotBecomeAWildcard()
    {
        // A run that folds to nothing (a zero-width space) disappears: the glob
        // below is the suffix pattern *ab, not a wildcard at its start.
        const ExcludeMatcher suffix({"\xE2\x80\x8B*ab", ExcludeScope::AnyField});
        NT_VERIFY(suffix.matches(foldedRec("xab", "/m/a.flac")));
        NT_VERIFY(!suffix.matches(foldedRec("abx", "/m/b.flac")));
        NT_VERIFY(!ExcludeMatcher({"\xE2\x80\x8B", ExcludeScope::AnyField}).isValid());
    }

    void foldedWildcardLookalikesRemainLiteral()
    {
        const ExcludeMatcher substring({"a\xEF\xBC\x8A" "b", ExcludeScope::AnyField});
        NT_VERIFY(substring.matches(foldedRec("a*b", "/m/a.flac")));
        NT_VERIFY(!substring.matches(foldedRec("axb", "/m/b.flac")));
        // With ? the glob becomes a regex, where the folded * must stay escaped.
        const ExcludeMatcher regex({"a\xEF\xBC\x8A" "b?", ExcludeScope::AnyField});
        NT_VERIFY(regex.matches(foldedRec("a*bX", "/m/c.flac")));
        NT_VERIFY(!regex.matches(foldedRec("axbX", "/m/d.flac")));
    }

    void asciiGlobMatchingRemainsCaseInsensitive()
    {
        const SearchRecord r = foldedRec("Live in London 2003", "/m/a.flac");
        NT_VERIFY(ExcludeMatcher({"LIVE*2003", ExcludeScope::AnyField}).matches(r));
        NT_VERIFY(!ExcludeMatcher({"STUDIO*2003", ExcludeScope::AnyField}).matches(r));
    }

    void repeatedStarsActLikeOne()
    {
        const SearchRecord song = foldedRec("Song", "/music/song.flac");
        for (const char *glob : {"*", "**", "***", "*****"})
            NT_VERIFY2(!ExcludeMatcher({glob, ExcludeScope::Path}).matches(song), glob);
        const ExcludeMatcher suffix({"**.mp3", ExcludeScope::Path});
        NT_VERIFY(suffix.matches(foldedRec("Song", "/music/song.mp3")));
        NT_VERIFY(!suffix.matches(foldedRec("Song", "/music/song.mp3.flac")));
        NT_VERIFY(ExcludeMatcher({"**/podcasts/**", ExcludeScope::Path})
                      .matches(foldedRec("Song", "/music/podcasts/song.flac")));
    }

    void pathScopeDoesNotMatchTitle()
    {
        ExcludeMatcher m({"live", ExcludeScope::Path});
        NT_VERIFY(!m.matches(rec("Live Forever", "/m/song.flac")));
    }

    void anyFieldScopeMatchesTitle()
    {
        ExcludeMatcher m({"live", ExcludeScope::AnyField});
        NT_VERIFY(m.matches(rec("Live Forever", "/m/song.flac")));
    }

    void matchAppliesExclusionsAndLowersTotal()
    {
        SearchIndex idx;
        std::vector<SearchRecord> recs;
        for (int i = 0; i < 3; ++i) {
            recs.push_back(rec("Blue Song", "/gak/Music/blue" + std::to_string(i) + ".flac"));
        }
        recs.push_back(rec("Blue Pod", "/gak/Podcasts/blue.mp3"));
        idx.build(recs);

        const ExclusionSet ex = compileExcludes({{"*/Podcasts/*", ExcludeScope::Path}});
        int total = -1;
        const auto results = idx.match(SearchQuery::parse("blue"), false, ex, &total);
        NT_COMPARE(total, 3); // the podcast was excluded before scoring
        NT_COMPARE(results.size(), std::size_t{3});
    }

    void hiddenMatchesFollowTheQueryAndCountEachRecordOnce()
    {
        SearchIndex idx;
        idx.build({
            rec("Blue One", "/music/blue.flac"),
            rec("Blue Two", "/hidden/blue.flac"),
            rec("Blue Three", "/hidden/blue3.flac"),
            rec("Green Four", "/hidden/green.flac"),
        });
        const ExclusionSet excludes = compileExcludes({
            {"*/hidden/*", ExcludeScope::Path},
            {"*/hidden/blue*", ExcludeScope::Path},
        });
        int visible = -1;
        int hidden = -1;
        const auto blue = idx.match(SearchQuery::parse("blue"), false,
                                    excludes, &visible, nullptr, nullptr, {}, &hidden);
        NT_COMPARE(visible, 1);
        NT_COMPARE(hidden, 2);
        NT_COMPARE(blue.size(), std::size_t{1});

        const auto green = idx.match(SearchQuery::parse("green"), false,
                                     excludes, &visible, nullptr, nullptr, {}, &hidden);
        NT_COMPARE(visible, 0);
        NT_COMPARE(hidden, 1);
        NT_VERIFY(green.empty());

        idx.match(SearchQuery::parse(""), false, excludes,
                  &visible, nullptr, nullptr, {}, &hidden);
        NT_COMPARE(visible, 0);
        NT_COMPARE(hidden, 0);
    }

    void hiddenCountIsNotLimitedByDisplayedResults()
    {
        std::vector<SearchRecord> records;
        records.reserve(static_cast<std::size_t>(kMaxResults + 2));
        records.push_back(rec("Blue Visible", "/music/visible.flac"));
        for (int i = 0; i <= kMaxResults; ++i) {
            records.push_back(rec("Blue Hidden", "/hidden/" + std::to_string(i) + ".flac"));
        }
        SearchIndex idx;
        idx.build(std::move(records));
        const ExclusionSet excludes = compileExcludes({
            {"*/hidden/*", ExcludeScope::Path},
        });
        int visible = -1;
        int hidden = -1;
        const auto results = idx.match(SearchQuery::parse("blue"), false,
                                       excludes, &visible, nullptr, nullptr, {}, &hidden);
        NT_COMPARE(visible, 1);
        NT_COMPARE(hidden, kMaxResults + 1);
        NT_COMPARE(results.size(), std::size_t{1});
    }

    void narrowingRetainsHiddenCandidates()
    {
        SearchIndex idx;
        idx.build({
            rec("Blue Alpha", "/music/a.flac"),
            rec("Blue Alpha", "/hidden/a.flac"),
            rec("Blue Beta", "/hidden/b.flac"),
        });
        const ExclusionSet excludes = compileExcludes({
            {"*/hidden/*", ExcludeScope::Path},
        });
        NarrowingCache cache;
        int visible = -1;
        int hidden = -1;
        cache.run(idx, SearchQuery::parse("blue"), false,
                  excludes, 1, &visible, {}, &hidden);
        NT_COMPARE(visible, 1);
        NT_COMPARE(hidden, 2);
        cache.run(idx, SearchQuery::parse("blue alpha"), false,
                  excludes, 1, &visible, {}, &hidden);
        NT_COMPARE(visible, 1);
        NT_COMPARE(hidden, 1);
        cache.run(idx, SearchQuery::parse("blue"), false,
                  {}, 2, &visible, {}, &hidden);
        NT_COMPARE(visible, 3);
        NT_COMPARE(hidden, 0);
        cache.run(idx, SearchQuery::parse("blue"), true,
                  excludes, 3, &visible, {}, &hidden);
        NT_COMPARE(visible, 1);
        NT_COMPARE(hidden, 2);
    }
};

NT_MAIN(TestExclusion)
