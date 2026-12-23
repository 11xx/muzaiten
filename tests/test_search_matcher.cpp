#include "NativeTest.h"
#include "search/SearchMatcher.h"
#include "search/SearchQuery.h"

#include <climits>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Search;

namespace {

MatchField field(MatchFieldRole role, std::string_view text, int weight = 0)
{
    return makeField(role, std::string(text), weight);
}

MatchDocument doc(int row, std::vector<MatchField> fields, std::vector<MatchNumeric> numeric = {})
{
    return {row, std::move(fields), std::move(numeric)};
}

bool matches(const MatchDocument &document, std::string_view query, bool fuzzy = false)
{
    return matchDocument(document, SearchQuery::parse(std::string(query)), fuzzy) != INT_MIN;
}

} // namespace

class TestSearchMatcher final {
public:
    NT_SUITE(TestSearchMatcher)
        NT_CASE(freeTextMatchesAnyExposedField)
        NT_CASE(fieldPrefixesRouteToExpectedFields)
        NT_CASE(extensionAndCodecAreSeparateQuestions)
        NT_CASE(allTermsMustMatch)
        NT_CASE(negatedTermExcludesMatchingDocument)
        NT_CASE(anchorsWork)
        NT_CASE(fuzzyModeMatchesSubsequence)
        NT_CASE(fuzzyModeOperatorsFollowFzf)
        NT_CASE(fuzzyFreeTextMatchesOnePathComponent)
        NT_CASE(boundaryTermMatchesWholeWords)
        NT_CASE(boundaryTermNegatesAndAnchors)
        NT_CASE(barTermOrsAdjacentTerms)
        NT_CASE(barTermOrsNegatedAlternatives)
        NT_CASE(barTermKeepsFieldPrefixes)
        NT_CASE(barGroupScoresItsBestAlternative)
        NT_CASE(numericTermsOnlyMatchExposedValues)
        NT_CASE(displayOrderIsPreserved)
        NT_CASE(foldedDiacriticMatchingBothDirections)
        NT_CASE(foldedScriptMatching)
        NT_CASE(romajiMatchesKanaTitle)
    NT_END_SUITE()

    void freeTextMatchesAnyExposedField()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, "So What"),
            field(MatchFieldRole::Artist, "Miles Davis"),
        });
        NT_VERIFY(matches(document, "miles"));
        NT_VERIFY(matches(document, "what"));
    }

    void fieldPrefixesRouteToExpectedFields()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, "Song Title"),
            field(MatchFieldRole::Artist, "Track Artist"),
            field(MatchFieldRole::AlbumArtist, "Album Artist"),
            field(MatchFieldRole::Album, "Album Name"),
            field(MatchFieldRole::Path, "/music/artist/album/song.flac"),
            field(MatchFieldRole::Filename, "song.flac"),
            field(MatchFieldRole::Codec, "flac"),
            field(MatchFieldRole::Extension, "flac"),
        });

        NT_VERIFY(matches(document, "title:song"));
        NT_VERIFY(matches(document, "artist:track"));
        NT_VERIFY(matches(document, "artist:album"));
        NT_VERIFY(matches(document, "albumartist:album"));
        NT_VERIFY(matches(document, "aa:album"));
        NT_VERIFY(matches(document, "album:name"));
        NT_VERIFY(matches(document, "path:/music"));
        NT_VERIFY(matches(document, "file:song"));
        NT_VERIFY(matches(document, "codec:fla"));
        NT_VERIFY(matches(document, "ext:flac"));
        NT_VERIFY(!matches(document, "ext:mp3"));
    }

    // An Ogg file names its container, not its codec. Each term answers the
    // question it is named for, and neither answers the other's.
    void extensionAndCodecAreSeparateQuestions()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Filename, "song.oga"),
            field(MatchFieldRole::Codec, "vorbis"),
            field(MatchFieldRole::Extension, "oga"),
        });

        NT_VERIFY(matches(document, "ext:oga"));
        NT_VERIFY(matches(document, "codec:vorbis"));
        NT_VERIFY(!matches(document, "ext:vorbis"));
        NT_VERIFY(!matches(document, "codec:oga"));
    }

    void allTermsMustMatch()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, "Blue in Green"),
            field(MatchFieldRole::Artist, "Miles Davis"),
        });
        NT_VERIFY(matches(document, "blue miles"));
        NT_VERIFY(!matches(document, "blue coltrane"));
    }

    void negatedTermExcludesMatchingDocument()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, "Blue in Green"),
            field(MatchFieldRole::Artist, "Miles Davis"),
        });
        NT_VERIFY(matches(document, "miles !red"));
        NT_VERIFY(!matches(document, "miles !blue"));
    }

    void anchorsWork()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, "Blue in Green"),
        });
        NT_VERIFY(matches(document, "^blue"));
        NT_VERIFY(matches(document, "green$"));
        NT_VERIFY(!matches(document, "^green"));
    }

    void fuzzyModeMatchesSubsequence()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, "So What"),
        });
        NT_VERIFY(matches(document, "sw", true));
        NT_VERIFY(!matches(document, "sx", true));
    }

    // fzf's operators keep fzf's meaning in fuzzy mode: `!` excludes exact
    // substrings, `'` flips a term's exactness, `^` and `$` anchor exactly. A
    // fuzzy negation would drop "abc" for `!ac`; an anchor read as a plain
    // fuzzy term would let `^ac` match it.
    void fuzzyModeOperatorsFollowFzf()
    {
        const MatchDocument document = doc(0, {field(MatchFieldRole::Title, "abc")});
        NT_VERIFY(matches(document, "ac", true));
        NT_VERIFY(matches(document, "!ac", true));
        NT_VERIFY(!matches(document, "!bc", true));
        NT_VERIFY(!matches(document, "!'ac", true));
        NT_VERIFY(matches(document, "!'ca", true));
        NT_VERIFY(!matches(document, "'ac", true));
        NT_VERIFY(matches(document, "'bc", true));
        NT_VERIFY(!matches(document, "^ac", true));
        NT_VERIFY(matches(document, "^ab", true));
        NT_VERIFY(!matches(document, "ac$", true));
        NT_VERIFY(matches(document, "bc$", true));
        NT_VERIFY(!matches(document, "^ab$", true));
        NT_VERIFY(matches(document, "^abc$", true));
    }

    // A fuzzy free-text term aligns inside one folder or file name of a path,
    // in the panel filters as in the library index; `path:` spans the path.
    void fuzzyFreeTextMatchesOnePathComponent()
    {
        const MatchDocument document = doc(0, {field(MatchFieldRole::Path, "/a/c/zzz.bin")});
        NT_VERIFY(!matches(document, "ac", true));
        NT_VERIFY(matches(document, "path:ac", true));
        NT_VERIFY(matches(document, "zb", true));
    }

    // `'word'` matches the exact text with a word boundary at both ends, as
    // fzf's exact-boundary match does: the field's start or end, or a
    // character that is neither a letter, a digit nor a combining mark,
    // apostrophes and underscores included. Read as a literal quote, the term
    // would match nothing; read as a substring, `'ock'` would match "Rock".
    void boundaryTermMatchesWholeWords()
    {
        const MatchDocument rock = doc(0, {field(MatchFieldRole::Title, "Rock and Roll")});
        const MatchDocument punctuated = doc(1, {field(MatchFieldRole::Title, "Don't Stop (Live_Take)")});
        const MatchDocument han = doc(2, {field(MatchFieldRole::Title, "东京 夜曲")});
        const MatchDocument hanRun = doc(3, {field(MatchFieldRole::Title, "东京都")});
        for (const bool fuzzy : {false, true}) {
            NT_VERIFY(matches(rock, "'rock'", fuzzy));        // field start
            NT_VERIFY(matches(rock, "'roll'", fuzzy));        // field end
            NT_VERIFY(matches(rock, "'and'", fuzzy));         // between spaces
            NT_VERIFY(!matches(rock, "'ock'", fuzzy));
            NT_VERIFY(!matches(rock, "'ro'", fuzzy));
            NT_VERIFY(!matches(rock, "'rl'", fuzzy));         // exact even in fuzzy mode
            NT_VERIFY(matches(punctuated, "'don'", fuzzy));   // before an apostrophe
            NT_VERIFY(matches(punctuated, "'t'", fuzzy));     // after one
            NT_VERIFY(matches(punctuated, "'live'", fuzzy));  // after '(' and before '_'
            NT_VERIFY(matches(punctuated, "'take'", fuzzy));  // between '_' and ')'
            NT_VERIFY(!matches(punctuated, "'liv'", fuzzy));
            NT_VERIFY(matches(han, "'东京'", fuzzy));
            NT_VERIFY(!matches(hanRun, "'东京'", fuzzy));     // ideographs are letters
        }
    }

    // `!'word'` excludes whole-word matches only, and an anchor outside the
    // quotes pins the word to the field's start or end.
    void boundaryTermNegatesAndAnchors()
    {
        const MatchDocument rock = doc(0, {field(MatchFieldRole::Title, "Rock and Roll")});
        const MatchDocument rocky = doc(1, {field(MatchFieldRole::Title, "Rocky Road")});
        for (const bool fuzzy : {false, true}) {
            NT_VERIFY(!matches(rock, "!'rock'", fuzzy));
            NT_VERIFY(matches(rocky, "!'rock'", fuzzy));
            NT_VERIFY(matches(rock, "^'rock'", fuzzy));
            NT_VERIFY(!matches(rocky, "^'rock'", fuzzy));
            NT_VERIFY(matches(rocky, "^rock", fuzzy));
            NT_VERIFY(matches(rock, "'and'", fuzzy));
            NT_VERIFY(!matches(rock, "'and'$", fuzzy));
            NT_VERIFY(matches(rock, "'roll'$", fuzzy));
            NT_VERIFY(matches(rock, "'title:roll'", fuzzy));
            NT_VERIFY(!matches(rock, "'title:rol'", fuzzy));
        }
    }

    // A lone `|` between terms ORs them, binding tighter than the AND between
    // terms: `^core go$ | rb$ | py$` needs "core" at the start and one of the
    // three endings. Read as a literal "|", the query would match nothing.
    void barTermOrsAdjacentTerms()
    {
        const std::vector<MatchDocument> documents = {
            doc(0, {field(MatchFieldRole::Title, "core main go")}),
            doc(1, {field(MatchFieldRole::Title, "core lib rb")}),
            doc(2, {field(MatchFieldRole::Title, "core tool py")}),
            doc(3, {field(MatchFieldRole::Title, "core page js")}),
            doc(4, {field(MatchFieldRole::Title, "lib go")}),
        };
        for (const bool fuzzy : {false, true}) {
            std::vector<int> rows;
            for (const PanelMatch &m : matchDocumentsInDisplayOrder(
                     documents, SearchQuery::parse("^core go$ | rb$ | py$"), fuzzy)) {
                rows.push_back(m.row);
            }
            NT_COMPARE(rows, (std::vector<int>{0, 1, 2}));
            NT_VERIFY(matches(documents[4], "js | go", fuzzy));
            NT_VERIFY(!matches(documents[4], "js | py", fuzzy));
            // A trailing bar is ignored; a leading or doubled one is literal text.
            NT_VERIFY(matches(documents[4], "go |", fuzzy));
            NT_VERIFY(!matches(documents[4], "| go", fuzzy));
            NT_VERIFY(!matches(documents[4], "js | | go", fuzzy));
            NT_VERIFY(matches(doc(5, {field(MatchFieldRole::Title, "a|b")}),
                              "a|b", fuzzy));
        }
    }

    // A negated alternative is satisfied by its absence, as in fzf:
    // `!live | acoustic` keeps every track without "live" and the live
    // acoustic takes.
    void barTermOrsNegatedAlternatives()
    {
        const MatchDocument live = doc(0, {field(MatchFieldRole::Title, "Song (Live)")});
        const MatchDocument liveAcoustic = doc(1, {field(MatchFieldRole::Title, "Song (Live Acoustic)")});
        const MatchDocument studio = doc(2, {field(MatchFieldRole::Title, "Song")});
        for (const bool fuzzy : {false, true}) {
            NT_VERIFY(!matches(live, "!live | acoustic", fuzzy));
            NT_VERIFY(matches(liveAcoustic, "!live | acoustic", fuzzy));
            NT_VERIFY(matches(studio, "!live | acoustic", fuzzy));
            NT_VERIFY(matches(live, "song !live | !acoustic", fuzzy));
            NT_VERIFY(!matches(liveAcoustic, "song !live | !acoustic", fuzzy));
        }
    }

    // Field prefixes keep their field inside an OR group.
    void barTermKeepsFieldPrefixes()
    {
        const MatchDocument byArtist = doc(0, {field(MatchFieldRole::Artist, "Miles Davis"),
                                               field(MatchFieldRole::Title, "So What")});
        const MatchDocument byAlbum = doc(1, {field(MatchFieldRole::Album, "Davis Sessions"),
                                              field(MatchFieldRole::Title, "Blue")});
        const MatchDocument byTitle = doc(2, {field(MatchFieldRole::Title, "Davis Song")});
        const MatchDocument year = doc(3, {field(MatchFieldRole::Title, "Old")},
                                       {{TermKind::Year, 1959}});
        for (const bool fuzzy : {false, true}) {
            const std::string_view query = "artist:davis | album:davis";
            NT_VERIFY(matches(byArtist, query, fuzzy));
            NT_VERIFY(matches(byAlbum, query, fuzzy));
            NT_VERIFY(!matches(byTitle, query, fuzzy));
            NT_VERIFY(matches(year, "year:<1960 | year:>2010", fuzzy));
            NT_VERIFY(!matches(year, "year:>1960 | title:new", fuzzy));
        }
    }

    // A record that matches several alternatives ranks by its best one.
    void barGroupScoresItsBestAlternative()
    {
        const MatchDocument document = doc(0, {field(MatchFieldRole::Title, "Blue"),
                                               field(MatchFieldRole::Path, "/x/green.flac")});
        const SearchQuery title = SearchQuery::parse("blue");
        const SearchQuery either = SearchQuery::parse("green | blue");
        NT_COMPARE(matchDocument(document, either, false), matchDocument(document, title, false));
    }

    void numericTermsOnlyMatchExposedValues()
    {
        const MatchDocument document = doc(0,
            {field(MatchFieldRole::Title, "HiRes Track")},
            {
                {TermKind::Year, 2024},
                {TermKind::Rating, 90},
                {TermKind::SampleRateHz, 96000},
            });

        NT_VERIFY(matches(document, "year:>=2020"));
        NT_VERIFY(matches(document, "rating:>=80"));
        NT_VERIFY(matches(document, "khz:>=96"));
        NT_VERIFY(!matches(document, "dur:>3:00"));
    }

    void displayOrderIsPreserved()
    {
        const std::vector<MatchDocument> documents = {
            doc(7, {field(MatchFieldRole::Title, "Beta Match")}),
            doc(2, {field(MatchFieldRole::Title, "Alpha Match")}),
            doc(5, {field(MatchFieldRole::Title, "Nope")}),
        };

        const std::vector<PanelMatch> found = matchDocumentsInDisplayOrder(documents, SearchQuery::parse("match"), false);
        NT_COMPARE(found.size(), std::size_t{2});
        NT_COMPARE(found.at(0).row, 7);
        NT_COMPARE(found.at(1).row, 2);
    }

    void foldedDiacriticMatchingBothDirections()
    {
        const MatchDocument accented = doc(0, {field(MatchFieldRole::Title, "Café del Mar")});
        NT_VERIFY(matches(accented, "cafe"));            // plain query -> accented title
        NT_VERIFY(matches(accented, "café"));            // accented query -> accented title

        const MatchDocument plain = doc(1, {field(MatchFieldRole::Title, "cafe society")});
        NT_VERIFY(matches(plain, "café"));               // accented query -> plain title (reverse)
    }

    void foldedScriptMatching()
    {
        const MatchDocument greek = doc(0, {field(MatchFieldRole::Artist, "Μάνος")});
        NT_VERIFY(matches(greek, "manos"));

        const MatchDocument cyrillic = doc(1, {field(MatchFieldRole::Artist, "Чайковский")});
        NT_VERIFY(matches(cyrillic, "chaikov"));
    }

    void romajiMatchesKanaTitle()
    {
        // The headline goal: type romaji (whole-word or syllable-by-syllable)
        // and match a kana title via orderless substring AND.
        const MatchDocument kana = doc(0, {field(MatchFieldRole::Title, "さんしんのはな")});
        NT_VERIFY(matches(kana, "sanshin no hana"));
        NT_VERIFY(matches(kana, "san shin no ha na"));

        // Kanji passes through, so typing the original characters still matches.
        const MatchDocument kanji = doc(1, {field(MatchFieldRole::Title, "三線の花")});
        NT_VERIFY(matches(kanji, "三線"));
    }
};

NT_MAIN(TestSearchMatcher)
