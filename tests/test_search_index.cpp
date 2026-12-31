#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/Utf8.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dlfcn.h>
#include <pthread.h>
#endif

using namespace Search;
namespace native = muzaiten::native;

#ifdef __linux__
namespace {

std::atomic<bool> g_injectPthreadCreate{false};
pthread_t g_injectThread{};
std::atomic<int> g_pthreadAttempts{0};
std::atomic<int> g_pthreadFailFrom{0};

using PthreadCreateFn = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);

} // namespace

extern "C" int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                              void *(*startRoutine)(void *), void *arg)
{
    static const auto realCreate = reinterpret_cast<PthreadCreateFn>(dlsym(RTLD_NEXT, "pthread_create"));
    if (g_injectPthreadCreate.load(std::memory_order_acquire)
        && pthread_equal(pthread_self(), g_injectThread)) {
        const int attempt = g_pthreadAttempts.fetch_add(1, std::memory_order_relaxed) + 1;
        const int failFrom = g_pthreadFailFrom.load(std::memory_order_relaxed);
        if (failFrom > 0 && attempt >= failFrom) return EAGAIN;
    }
    return realCreate(thread, attr, startRoutine, arg);
}
#endif

namespace {

std::string fromUcs4(std::u32string_view s)
{
    std::string out;
    for (char32_t cp : s) {
        native::appendUtf8(out, cp);
    }
    return out;
}

SearchRecord makeRecord(std::string_view title,
                        std::string_view artist,
                        std::string_view album,
                        std::string_view path = {},
                        std::string_view date = {},
                        std::string_view codec = {},
                        int sampleRateHz = 0,
                        int bitrateKbps = 0,
                        int channels = 0,
                        int rating = -1)
{
    SearchRecord r;
    r.title           = std::string(title);
    r.artistName      = std::string(artist);
    r.albumArtistName = std::string(artist);
    r.albumTitle      = std::string(album);
    r.date            = std::string(date);
    const auto slash  = path.rfind('/');
    const std::string_view fn = slash == std::string_view::npos ? path : path.substr(slash + 1);
    r.filename        = std::string(fn);
    r.path            = std::string(path);
    r.codec           = std::string(codec);
    r.sampleRateHz    = sampleRateHz;
    r.bitrateKbps     = bitrateKbps;
    r.channels        = channels;
    r.rating0To100    = rating;
    r.normTitle       = native::toLowerUnicode(title);
    r.normArtist      = native::toLowerUnicode(artist);
    r.normAlbumArtist = r.normArtist;
    r.normAlbum       = native::toLowerUnicode(album);
    r.normFilename    = native::toLowerUnicode(fn);
    r.normPath        = native::toLowerUnicode(path);
    return r;
}

SearchRecord foldedPath(std::string_view path)
{
    SearchRecord record = makeRecord({}, {}, {}, path);
    foldRecordNorms(record);
    return record;
}

} // namespace

class TestSearchIndex final {
public:
    NT_SUITE(TestSearchIndex)
        NT_CASE(persistenceSnapshotSurvivesClearAndRebuild)
        NT_CASE(folderTreePreservesPlainResults)
        NT_CASE(fuzzyPathStaysInsideAComponent)
        NT_DATA_CASE(fuzzyIndexAgreesWithPerRecordMatcher)
        NT_DATA_CASE(boundaryAndOrAgreeWithPerRecordMatcher)
        NT_CASE(boundaryAndOrHighlight)
        NT_CASE(highlightsNamesTypedWithoutTheirSigns)
        NT_CASE(fuzzyPathHighlightUsesOneComponent)
        NT_CASE(emptyQuery_returnsNothing)
        NT_CASE(singleTermMatchesTitle)
        NT_CASE(orderlessAnd_bothTermsMustMatch)
        NT_CASE(noMatchIfOnlyPartialAndMatch)
        NT_CASE(smartCase_lowercaseIsCI)
        NT_CASE(negatedTerm)
        NT_CASE(fieldToken_artist)
        NT_CASE(fieldToken_ext)
        NT_CASE(fieldToken_khz_ge)
        NT_CASE(fieldToken_rating_ge)
        NT_CASE(rankingByScore)
        NT_CASE(refactorStillScoreSortsInsteadOfDisplayOrder)
        NT_CASE(fuzzyMode_matchesSubsequence)
        NT_CASE(highlightPositionsPopulated)
        NT_CASE(highlightTriesAlternateReadingsPerTerm)
        NT_CASE(multipleTermsHighlightAllMatchesPerField)
        NT_CASE(extendedFoldEnablesRomajiMatching)
        NT_CASE(romanizedQueriesFindNonLatinArtists)
        NT_CASE(conventionalKoreanNameQueriesFindHangul)
        NT_CASE(chinesePolyphoneQueriesMatchBothReadings)
        NT_CASE(crossScriptSearchFixtureMatrix)
        NT_CASE(crossScriptReadingCollisionsKeepFieldRank)
        NT_CASE(queriesInTheirOwnScriptFindTextContainingThem)
        NT_CASE(highlightFollowsAlternateReadings)
        NT_CASE(anchorsApplyToEachFoldedForm)
        NT_CASE(appendGrowsIndexIncrementally)
        NT_CASE(highlightMapsFoldedPositionsToDisplayChars)
        NT_CASE(highlightCoversWholeCharactersInEveryScript)
        NT_CASE(largeIndex_parallelScanCoversEveryRowOnce)
        NT_CASE(batchFoldMatchesSerialFoldInOrder)
        NT_CASE(batchFoldDegradesWhenThreadCreationFails)
        NT_CASE(koreanRieulHieutLateralizationRecall)
        NT_CASE(tiedChineseSegmentationRecall)
        NT_CASE(escapedSpaceWholeWordPhraseMatching)
        NT_CASE(totalMatchesReported)
    NT_END_SUITE()

    void persistenceSnapshotSurvivesClearAndRebuild()
    {
        SearchIndex index;
        index.build({makeRecord("Original", {}, {})});
        const std::vector<SearchRecord> snapshot = index.records();
        const auto generation = index.generation();
        index.clear();
        NT_VERIFY(index.isEmpty());
        NT_VERIFY(index.generation() != generation);
        NT_COMPARE(index.records().capacity(), std::size_t{0});
        index.append({makeRecord("Latest", {}, {})});
        NT_COMPARE(snapshot.front().title, std::string("Original"));
        NT_COMPARE(index.records().front().title, std::string("Latest"));
    }

    void folderTreePreservesPlainResults()
    {
        const std::vector<SearchRecord> records = {
            foldedPath("/Music/Shared/Alpha/song.flac"),
            foldedPath("/Music/Shared/Beta/other.mp3"),
            foldedPath("/Other/Shared/Alpha/third.flac"),
            foldedPath("/Рыбин/Борисенкоі/song.flac"),
            foldedPath("/Рыбин/Борисенкоі/друга.flac"),
            foldedPath("/Музика/Яблуко/пісня.flac"),
            foldedPath("mpd:station"),
            foldedPath("baretrack.flac"),
            foldedPath("Music／Shared／Fullwidth.flac"),
        };
        SearchIndex built;
        built.build(records);
        SearchIndex appended;
        appended.append(std::vector<SearchRecord>(records.begin(), records.begin() + 3));
        appended.append(std::vector<SearchRecord>(records.begin() + 3, records.begin() + 7));
        appended.append(std::vector<SearchRecord>(records.begin() + 7, records.end()));
        SearchIndex cleared;
        cleared.build({foldedPath("obsolete/name.flac")});
        cleared.clear();
        cleared.build(records);

        const std::vector<std::string> queries = {
            "music", "shared", "alpha", "song", "path:shared", "path:music",
            "path:mpd", "station", "baretrack", "fullwidth", "ry", "borys",
            "path:ry", "path:borys", "^path:music", "path:shared/alpha",
            "'music", "!shared", "shared song", "shared !beta",
        };
        for (const std::string &text : queries) {
            const SearchQuery query = SearchQuery::parse(text);
            struct Hit { int score; int index; };
            std::vector<Hit> expected;
            for (std::size_t i = 0; i < records.size(); ++i) {
                const int score = matchSearchRecord(records[i], query, false);
                if (score != INT_MIN) expected.push_back({score, static_cast<int>(i)});
            }
            std::sort(expected.begin(), expected.end(), [](const Hit &a, const Hit &b) {
                return a.score != b.score ? a.score > b.score : a.index < b.index;
            });
            for (const SearchIndex *index : {&built, &appended, &cleared}) {
                int total = -1;
                const auto actual = index->match(query, false, {}, &total);
                NT_COMPARE(total, static_cast<int>(expected.size()));
                NT_COMPARE(actual.size(), expected.size());
                for (std::size_t i = 0; i < actual.size(); ++i) {
                    NT_COMPARE(actual[i].index, expected[i].index);
                    NT_COMPARE(actual[i].score, expected[i].score);
                }
            }
        }
        for (const std::string &text : {std::string("shared"), std::string("song"),
                                        std::string("borys"), std::string("path:ry")}) {
            const SearchQuery query = SearchQuery::parse(text);
            const auto expected = built.match(query, true);
            for (const SearchIndex *index : {&appended, &cleared}) {
                const auto actual = index->match(query, true);
                NT_COMPARE(actual.size(), expected.size());
                for (std::size_t i = 0; i < actual.size(); ++i) {
                    NT_COMPARE(actual[i].index, expected[i].index);
                    NT_COMPARE(actual[i].score, expected[i].score);
                }
            }
        }
    }

    void fuzzyPathStaysInsideAComponent()
    {
        SearchIndex index;
        index.build({foldedPath("/a/c/zzz.bin"),
                     foldedPath("/ac/zzz.bin"),
                     foldedPath("/root/zzz.bin")});
        const auto free = index.match(SearchQuery::parse("ac"), true);
        NT_COMPARE(free.size(), std::size_t{1});
        NT_COMPARE(free[0].index, 1);
        const auto scoped = index.match(SearchQuery::parse("path:ac"), true);
        NT_COMPARE(scoped.size(), std::size_t{2});
    }

    // Each case is one class of record the index used to decide differently
    // from the per-record matcher. The index and the matcher must agree on
    // every record's membership and score, and the matcher must hold the
    // documented rule.
    void fuzzyIndexAgreesWithPerRecordMatcher_data()
    {
        // The matcher let a fuzzy free-text term span folders, so the index,
        // which aligns inside one folder or file name, dropped the record.
        nt::addRow("term spanning folders", std::string("/a/c/zzz.bin"), std::string("ac"), false);
        // A negated term was a fuzzy exclusion: the matcher excluded letters
        // spanning folders that the index let through. `!` is exact.
        nt::addRow("negation spanning folders", std::string("/a/c/zzz.bin"), std::string("!ac"), true);
        nt::addRow("negation inside a folder", std::string("/abc/zzz.bin"), std::string("!ac"), true);
        // Both matched, but the matcher scored the alignment inside the whole
        // path while the index scored it inside the file name, so rank differed.
        nt::addRow("score of a file name", std::string("/xy/ab.flac"), std::string("ab"), true);
    }

    void fuzzyIndexAgreesWithPerRecordMatcher()
    {
        const auto &[path, query, referenceMatches] = nt::fetch<std::string, std::string, bool>();
        const SearchRecord record = foldedPath(path);
        const SearchQuery parsed = SearchQuery::parse(query);
        const int reference = matchSearchRecord(record, parsed, true);
        SearchIndex index;
        index.build({record});
        int total = -1;
        const auto results = index.match(parsed, true, {}, &total);
        NT_COMPARE(total, reference != INT_MIN ? 1 : 0);
        NT_COMPARE(static_cast<int>(results.size()), total);
        if (total) NT_COMPARE(results.front().score, reference);
        NT_COMPARE(reference != INT_MIN, referenceMatches);
    }

    // The index answers `'word'` and `|` exactly as the per-record matcher
    // does, through its folder table, masks and bounds, and both hold the
    // documented rules: a word inside a folder or file name is bounded by '/'
    // and '.', a letter outside the BMP continues a word, and so does a
    // combining mark.
    void boundaryAndOrAgreeWithPerRecordMatcher_data()
    {
        nt::addRow("word in a folder", std::string("'rock'"), std::vector<int>{0, 1});
        nt::addRow("part of a folder", std::string("'roc'"), std::vector<int>{});
        nt::addRow("word in a file name", std::string("'roll'"), std::vector<int>{0});
        nt::addRow("path field", std::string("'path:rock'"), std::vector<int>{0, 1});
        nt::addRow("single letter", std::string("'a'"), std::vector<int>{2});
        nt::addRow("negated word", std::string("!'rock'"), std::vector<int>{2, 3, 4, 5});
        nt::addRow("astral letter continues a word",
                   std::string("'\xf0\xa0\x80\x80'"), std::vector<int>{3});
        nt::addRow("mark continues a word",
                   std::string("'\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4'"),
                   std::vector<int>{});
        nt::addRow("whole word with marks",
                   std::string("'\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4\xe0\xa5\x87'"),
                   std::vector<int>{4});
        nt::addRow("alternatives", std::string("jazz | 'rock'"), std::vector<int>{0, 1, 2});
        nt::addRow("alternatives and a term", std::string("jazz | rock 'roll'"), std::vector<int>{0});
        nt::addRow("negated alternative", std::string("!rock | jazz"), std::vector<int>{2, 3, 4, 5});
        nt::addRow("field alternatives", std::string("artist:quiet | title:a"), std::vector<int>{1, 2});
        nt::addRow("anchored alternatives", std::string("^/m | ^a"), std::vector<int>{0, 1, 2, 3, 4, 5});
    }

    void boundaryAndOrAgreeWithPerRecordMatcher()
    {
        const auto &[query, expected] = nt::fetch<std::string, std::vector<int>>();
        const std::vector<SearchRecord> records = {
            makeRecord("Night", "Loud", "One", "/music/rock/roll.flac"),
            makeRecord("Day", "Quiet", "Two", "/music/rock/rolls.flac"),
            makeRecord("A jazz tune", "Quiet", "Three", "/music/rocks/x.flac"),
            makeRecord("\xf0\xa0\x80\x80 \xf0\xa0\x80\x80\xf0\xa0\x80\x81",
                       "Other", "Four", "/music/y.flac"),
            makeRecord("\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4\xe0\xa5\x87",
                       "Other", "Five", "/music/z.flac"),
            makeRecord("\xf0\xa0\x80\x81\xf0\xa0\x80\x80 \xf0\xa0\x80\x80\xf0\xa0\x80\x81",
                       "Other", "Six", "/music/w.flac"),
        };
        SearchIndex index;
        index.build(records);
        const SearchQuery parsed = SearchQuery::parse(query);
        for (const bool fuzzy : {false, true}) {
            std::vector<int> reference;
            for (std::size_t i = 0; i < records.size(); ++i) {
                if (matchSearchRecord(records[i], parsed, fuzzy) != INT_MIN) {
                    reference.push_back(static_cast<int>(i));
                }
            }
            NT_COMPARE(reference, expected);
            int total = -1;
            const auto results = index.match(parsed, fuzzy, {}, &total);
            NT_COMPARE(total, static_cast<int>(expected.size()));
            for (const ScoredResult &result : results) {
                NT_VERIFY(std::find(expected.begin(), expected.end(), result.index) != expected.end());
                NT_COMPARE(result.score, matchSearchRecord(records[static_cast<std::size_t>(result.index)], parsed, fuzzy));
            }
        }
    }

    void highlightsNamesTypedWithoutTheirSigns()
    {
        // The sign between two lit letters is lit with them.
        NT_COMPARE(highlightPositions("Don't Stop", SearchQuery::parse("dont"), HighlightField::Title, false),
                   (std::vector<int>{0, 1, 2, 3, 4}));
        NT_COMPARE(highlightPositions("Velmor & Kadra", SearchQuery::parse("and"), HighlightField::Artist, false),
                   (std::vector<int>{7}));
    }

    // Highlighting marks only the whole-word occurrences of `'word'`, and the
    // alternatives of an OR group that occur in the field.
    void boundaryAndOrHighlight()
    {
        for (const bool fuzzy : {false, true}) {
            NT_COMPARE(highlightPositions("Rocky Rock", SearchQuery::parse("'rock'"),
                                          HighlightField::Title, fuzzy),
                       (std::vector<int>{6, 7, 8, 9}));
            NT_COMPARE(highlightPositions("Rock Rocky", SearchQuery::parse("^'rock'"),
                                          HighlightField::Title, fuzzy),
                       (std::vector<int>{0, 1, 2, 3}));
            NT_COMPARE(highlightPositions("Blue Jazz", SearchQuery::parse("'jazz' | blue"),
                                          HighlightField::Title, fuzzy),
                       (std::vector<int>{0, 1, 2, 3, 5, 6, 7, 8}));
        }
    }

    void fuzzyPathHighlightUsesOneComponent()
    {
        const auto free = highlightPositions("/archive/acme/file.flac",
                                             SearchQuery::parse("ame"),
                                             HighlightField::Path, true);
        NT_COMPARE(free, (std::vector<int>{9, 11, 12}));
        const auto scoped = highlightPositions("/a/c/file.flac",
                                               SearchQuery::parse("path:ac"),
                                               HighlightField::Path, true);
        NT_VERIFY(std::find(scoped.begin(), scoped.end(), 1) != scoped.end());
        NT_VERIFY(std::find(scoped.begin(), scoped.end(), 3) != scoped.end());
    }

    void emptyQuery_returnsNothing()
    {
        SearchIndex idx;
        idx.build({makeRecord("So What", "Miles Davis", "Kind of Blue")});
        const SearchQuery q = SearchQuery::parse("");
        const auto results = idx.match(q, false);
        NT_VERIFY(results.empty());
    }

    void singleTermMatchesTitle()
    {
        SearchIndex idx;
        idx.build({makeRecord("So What", "Miles Davis", "Kind of Blue")});
        const auto results = idx.match(SearchQuery::parse("what"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.title, std::string("So What"));
    }

    void orderlessAnd_bothTermsMustMatch()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("So What", "Miles Davis", "Kind of Blue"),
            makeRecord("Autumn Leaves", "Miles Davis", "Workin'"),
        });
        // "blue miles": both must match somewhere
        const auto results = idx.match(SearchQuery::parse("blue miles"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.title, std::string("So What"));
    }

    void noMatchIfOnlyPartialAndMatch()
    {
        SearchIndex idx;
        idx.build({makeRecord("So What", "Miles Davis", "Kind of Blue")});
        const auto results = idx.match(SearchQuery::parse("blue bowie"), false);
        NT_VERIFY(results.empty());
    }

    void smartCase_lowercaseIsCI()
    {
        SearchIndex idx;
        idx.build({makeRecord("Kind of Blue", "Miles Davis", "Kind of Blue")});
        // lowercase query -> case-insensitive
        const auto results = idx.match(SearchQuery::parse("kind of blue"), false);
        NT_COMPARE(results.size(), std::size_t{1});
    }

    void negatedTerm()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("So What", "Miles Davis", "Kind of Blue"),
            makeRecord("Autumn Leaves", "Miles Davis", "Workin'"),
        });
        // All miles tracks except those matching "blue"
        const auto results = idx.match(SearchQuery::parse("miles !blue"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.title, std::string("Autumn Leaves"));
    }

    void fieldToken_artist()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("So What", "Miles Davis", "Kind of Blue"),
            makeRecord("Hello", "Adele", "21"),
        });
        const auto results = idx.match(SearchQuery::parse("artist:davis"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.artistName, std::string("Miles Davis"));
    }

    void fieldToken_ext()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("Track 1", "Artist", "Album", "/music/a.flac", {}, "flac"),
            makeRecord("Track 2", "Artist", "Album", "/music/b.mp3", {}, "mp3"),
        });
        const auto results = idx.match(SearchQuery::parse("ext:flac"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.codec, std::string("flac"));
    }

    void fieldToken_khz_ge()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("HiRes", "A", "B", {}, {}, {}, 96000, 0),
            makeRecord("RedBook", "A", "B", {}, {}, {}, 44100, 0),
        });
        const auto results = idx.match(SearchQuery::parse("khz:>=96"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.title, std::string("HiRes"));
    }

    void fieldToken_rating_ge()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("Loved", "A", "B", {}, {}, {}, 0, 0, 0, 90),
            makeRecord("Meh", "A", "B", {}, {}, {}, 0, 0, 0, 50),
        });
        const auto results = idx.match(SearchQuery::parse("rating:>=80"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results[0].rec.title, std::string("Loved"));
    }

    void rankingByScore()
    {
        // A title match should rank higher than a path-only match.
        SearchIndex idx;
        idx.build({
            makeRecord("Some Random Song", "Artist", "Album", "/music/miles/some_random_song.flac"),
            makeRecord("Miles Davis Special", "Artist", "Album", "/other/other.flac"),
        });
        const auto results = idx.match(SearchQuery::parse("miles"), false);
        // Both should match, title match should come first
        NT_COMPARE(results.size(), std::size_t{2});
        NT_COMPARE(results[0].rec.title, std::string("Miles Davis Special"));
    }

    void refactorStillScoreSortsInsteadOfDisplayOrder()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("Path Only", "Artist", "Album", "/music/blue/path_only.flac"),
            makeRecord("Blue Title", "Artist", "Album", "/music/zzz/blue_title.flac"),
        });
        const auto results = idx.match(SearchQuery::parse("blue"), false);
        NT_COMPARE(results.size(), std::size_t{2});
        NT_COMPARE(results[0].rec.title, std::string("Blue Title"));
    }

    void fuzzyMode_matchesSubsequence()
    {
        SearchIndex idx;
        idx.build({makeRecord("So What", "Miles Davis", "Kind of Blue")});
        // "sw" should match "So What" in fuzzy mode (s from "So", w from "What")
        const auto results = idx.match(SearchQuery::parse("sw"), true);
        NT_COMPARE(results.size(), std::size_t{1});
    }

    // Terms of one query can match different readings of the same text, and a
    // term scoped to another field marks nothing.
    void highlightTriesAlternateReadingsPerTerm()
    {
        const std::string title = "音乐观 Live";
        const auto both = highlightPositions(title, SearchQuery::parse("yinyueguan live"),
                                             HighlightField::Title, false);
        NT_COMPARE(both, (std::vector<int>{0, 1, 2, 4, 5, 6, 7}));
        NT_COMPARE(highlightPositions(title, SearchQuery::parse("live yinleguan"),
                                      HighlightField::Title, false), both);
        NT_VERIFY(highlightPositions(title, SearchQuery::parse("artist:live"),
                                     HighlightField::Title, false).empty());
        NT_VERIFY(highlightPositions(title, SearchQuery::parse("absent"),
                                     HighlightField::Title, false).empty());
    }

    void highlightPositionsPopulated()
    {
        // "what" matches title "So What" at positions 3-6
        const std::vector<int> pos = Search::highlightPositions(
            "So What",
            SearchQuery::parse("what"),
            Search::HighlightField::Title, false);
        NT_VERIFY(!pos.empty());
        NT_VERIFY(std::find(pos.begin(), pos.end(), 3) != pos.end());
        NT_VERIFY(std::find(pos.begin(), pos.end(), 6) != pos.end());
    }

    void multipleTermsHighlightAllMatchesPerField()
    {
        // Regression: every matching term must contribute its highlight ranges
        // to a field, not just the last one.
        const std::vector<int> pos = Search::highlightPositions(
            "The Nation Of One",
            SearchQuery::parse("the nation of one"),
            Search::HighlightField::Title, false);
        // "The Nation Of One" has 14 non-space characters; all should be highlighted.
        std::set<int> unique(pos.begin(), pos.end());
        NT_VERIFY(unique.size() >= 14);
    }

    void extendedFoldEnablesRomajiMatching()
    {
        // A kana/kanji title with a kana sort reading: the unified fold romanizes
        // both the title and the sort reading, so a romaji query matches, and
        // the raw sort name is folded in then freed.
        SearchRecord r = makeRecord("三線の花", "BEGIN", "Best");
        r.titleSort = "サンシンノハナ";
        foldRecordNorms(r);
        NT_VERIFY(r.titleSort.empty()); // folded in and reclaimed

        SearchIndex idx;
        idx.build({r});
        NT_COMPARE(idx.match(SearchQuery::parse("sanshin"), false).size(), std::size_t{1});
    }

    void romanizedQueriesFindNonLatinArtists()
    {
        SearchRecord korean = makeRecord("Song", "악단광칠", "Album");
        SearchRecord pronounced = makeRecord("한국어", "Artist", "Album");
        SearchRecord japanese = makeRecord("東京の夜", "Artist", "Album");
        for (SearchRecord *r : {&korean, &pronounced, &japanese}) foldRecordNorms(*r);

        SearchIndex idx;
        idx.build({korean, pronounced, japanese});
        const auto titleOf = [&](const std::string &query) {
            const auto results = idx.match(SearchQuery::parse(query), false);
            return results.size() == 1 ? results.front().rec.title : std::string();
        };
        NT_COMPARE(titleOf("ak dan chil"), std::string("Song"));
        NT_COMPARE(titleOf("악단"), std::string("Song"));
        NT_COMPARE(titleOf("hangugeo"), std::string("한국어"));
        NT_COMPARE(titleOf("hangukeo"), std::string("한국어"));
        NT_COMPARE(titleOf("tokyo"), std::string("東京の夜"));
        NT_COMPARE(titleOf("dongjing"), std::string("東京の夜"));
        NT_COMPARE(titleOf("東"), std::string("東京の夜"));
        NT_COMPARE(titleOf("^title:tokyo"), std::string("東京の夜"));

        SearchRecord mixed = makeRecord("한국어Müller", "Artist", "Album");
        foldRecordNorms(mixed);
        SearchIndex mixedIndex;
        mixedIndex.build({mixed});
        for (const char *query : {"hangugeoMüller", "hangugeomueller", "한국어mueller"}) {
            NT_VERIFY2(mixedIndex.match(SearchQuery::parse(query), false).size() == 1, query);
        }
    }

    void conventionalKoreanNameQueriesFindHangul()
    {
        SearchRecord artist = makeRecord("Song", "이지은", "Album");
        foldRecordNorms(artist);

        SearchIndex idx;
        idx.build({artist});
        const auto results = idx.match(SearchQuery::parse("lee jieun"), false);
        NT_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results.front().rec.artistName, std::string("이지은"));
    }

    void chinesePolyphoneQueriesMatchBothReadings()
    {
        SearchRecord record = makeRecord("长发", "Artist", "Album");
        foldRecordNorms(record);

        SearchIndex idx;
        idx.build({record});
        for (const char *query : {"zhangfa", "changfa"}) {
            const auto results = idx.match(SearchQuery::parse(query), false);
            NT_COMPARE(results.size(), std::size_t{1});
            NT_COMPARE(results.front().rec.title, std::string("长发"));
        }
    }

    void crossScriptSearchFixtureMatrix()
    {
        struct Fixture {
            const char *name;
            const char *title;
            const char *titleSort;
            const char *query;
            bool matches;
        };
        const Fixture fixtures[] = {
            {"thai-native", "ป๊อด ModernDog", "", "ป๊อด", true},
            {"thai-native-partial", "ป๊อด ModernDog", "", "ป๊อ", true},
            {"thai-pod", "ป๊อด ModernDog", "", "pod", true},
            {"thai-pot", "ป๊อด ModernDog", "", "pot", true},
            {"thai-artist-name", "ป๊อด ModernDog", "", "moderndog", true},
            {"thai-mark-known-gap", "ป๊อด ModernDog", "", "ป็อด", false},
            {"thai-different-mark-native", "ป็อด", "", "ป็อด", true},
            {"thai-short-o-pop", "ป็อป", "", "pop", true},
            {"thai-short-o-rock", "ร็อก", "", "rok", true},
            {"lao-native-partial", "ວຽງຈັນ", "", "ວຽງ", true},
            {"lao-standard", "ວຽງຈັນ", "", "viangchan", true},
            {"lao-french", "ວຽງຈັນ", "", "wiangjan", true},
            {"chinese-simplified-native", "音乐", "", "音乐", true},
            {"chinese-traditional-query", "音乐", "", "音樂", true},
            {"chinese-pinyin", "音樂", "", "yinyue", true},
            {"chinese-native-partial", "重庆", "", "重", true},
            {"chinese-polyphone-first", "长发", "", "changfa", true},
            {"chinese-polyphone-second", "长发", "", "zhangfa", true},
            {"japanese-kana", "さんしん", "", "sanshin", true},
            {"japanese-katakana", "サンシン", "", "sanshin", true},
            {"japanese-kanji-word", "三線", "", "sanshin", true},
            {"japanese-kanji-native-partial", "三線", "", "線", true},
            {"japanese-single-kanji-native", "線", "", "線", true},
            {"japanese-single-kanji-reading", "線", "", "sen", true},
            {"japanese-sort-tag", "三線の花", "Sanshin No Hana", "sanshin", true},
            {"metadata-sort-alias-only", "Sort metadata", "三線の花", "sanshin", true},
            {"korean-native-partial", "악단광칠", "", "악단", true},
            {"korean-standard", "악단광칠", "", "akdan", true},
            {"korean-conventional-name", "이지은", "", "lee jieun", true},
            {"indic-native-partial", "कमला", "", "कम", true},
            {"indic-common-reading", "कमला", "", "kamla", true},
            {"indic-full-vowel-reading", "कमला", "", "kamala", true},
            {"arabic-consonants", "سلام", "", "slam", true},
            {"arabic-common-reading", "سلام", "", "salam", true},
            {"hebrew-consonants", "שלום", "", "shlom", true},
            {"hebrew-common-reading", "שלום", "", "shalom", true},
            {"ukrainian-native", "Їхав Івась на коні", "", "Івась", true},
            {"ukrainian-primary-reading", "Їхав Івась на коні", "", "yikhav", true},
            {"ukrainian-alternate-reading", "Їхав Івась на коні", "", "jihav", true},
            {"mixed-script-native", "한국어Müller", "", "한국어", true},
            {"mixed-script-reading", "한국어Müller", "", "hangugeomueller", true},
            {"canonical-latin", "Café", "", "café", true},
            {"compatibility-kana", "ｶﾞ", "", "が", true},
            {"compatibility-kana-reading", "ｶﾞ", "", "ga", true},
            {"fullwidth-latin", "ＡＢＣ", "", "abc", true},
            {"mro-native", "𖩀𖩁𖩂", "", "𖩁", true},
            {"mro-unread", "𖩀𖩁𖩂", "", "ta", false},
            {"japanese-artist-sakamoto", "坂本龍一", "", "sakamoto", true},
            {"japanese-artist-yonezu", "米津玄師", "", "yonezu", true},
            {"japanese-artist-utada", "宇多田ヒカル", "", "utada", true},
            {"japanese-artist-shiina-ringo", "椎名林檎", "", "shiina ringo", true},
            {"song-guo-qian-shan", "過千山", "", "guo qian shan", true},
            {"song-sanshin-no-hana", "三線の花", "", "sanshin no hana", true},
            {"song-ak-dan-chil", "악단광칠", "", "ak dan chil", true},
            {"song-ne-lamai-kalinu", "Не ламай калину", "", "ne lamai kalinu", true},
            {"song-lao-duang-duean", "ลาวดวงเดือน", "", "lao duang duean", true},
            {"song-milo-mou-kokkino", "Μήλο μου κόκκινο", "", "milo mou kokkino", true},
            {"song-bjork", "Björk", "", "bjork", true},
            {"song-bjoerk", "Björk", "", "bjoerk", true},
            {"song-arirang", "아리랑", "", "arirang", true},
            {"song-sakura-kana", "さくらさくら", "", "sakura sakura", true},
            {"song-sakura-kanji", "桜 桜", "", "sakura sakura", true},
            {"song-molihua", "茉莉花", "", "molihua", true},
            {"song-kalinka", "Калинка", "", "kalinka", true},
            {"song-hava-nagila-pointed", "הָבָה נָגִילָה", "", "hava nagila", true},
            {"song-frere-jacques", "Frère Jacques", "", "frere jacques", true},
            {"repeat-mark-as-written", "佐々木", "", "佐々木", true},
            {"repeat-mark-written-out", "佐々木", "", "佐佐木", true},
            {"repeat-mark-reading", "佐々木", "", "sasaki", true},
        };

        // The native fold keeps Thai vowel and tone marks, so a U+0E47/U+0E4A
        // spelling difference is searchable only as written.
        for (const Fixture &fixture : fixtures) {
            SearchRecord record = makeRecord(fixture.title, "Artist", "Album");
            record.titleSort = fixture.titleSort;
            foldRecordNorms(record);

            SearchIndex index;
            index.build({record});
            const auto results = index.match(SearchQuery::parse(fixture.query), false);
            NT_VERIFY2(results.size() == (fixture.matches ? 1u : 0u), fixture.name);
            if (fixture.matches) NT_COMPARE(results.front().rec.title, std::string(fixture.title));
        }
    }

    void crossScriptReadingCollisionsKeepFieldRank()
    {
        SearchRecord simplifiedTitle = makeRecord("音乐", "Artist", "Album");
        SearchRecord traditionalArtist = makeRecord("Track", "音樂", "Album");
        foldRecordNorms(simplifiedTitle);
        foldRecordNorms(traditionalArtist);

        SearchIndex index;
        index.build({simplifiedTitle, traditionalArtist});
        const auto results = index.match(SearchQuery::parse("yinyue"), false);
        NT_COMPARE(results.size(), std::size_t{2});
        NT_COMPARE(results[0].rec.title, std::string("音乐"));
        NT_COMPARE(results[1].rec.title, std::string("Track"));
        NT_VERIFY(results[0].score > results[1].score);
    }

    void queriesInTheirOwnScriptFindTextContainingThem()
    {
        // A query typed in a script folds to its primary form, which must
        // occur in some fold of any text containing the query.
        const std::vector<std::pair<std::string, std::string>> cases = {
            {"パーティー", "テ"},
            {"パーティー", "ティ"},
            {"きゃく", "き"},
            {"きゃく", "ゃく"},
            {"հետ", "ետ"},
            {"Ուրախ", "րախ"},
            {"한국어", "국어"},
            {"東京の夜", "京の"},
            {"สวัสดี", "วัส"},
            {"Їхав Київ", "иїв"},
            {"こゝろ", "コヽロ"},
            {"つゞく", "ツヾク"},
            {"木々", "木〻"},
        };
        for (const auto &[text, query] : cases) {
            SearchRecord r = makeRecord(text, "Artist", "Album");
            foldRecordNorms(r);
            SearchIndex idx;
            idx.build({r});
            NT_VERIFY2(idx.match(SearchQuery::parse(query), false).size() == 1,
                       query + " in " + text);
        }
    }

    void highlightFollowsAlternateReadings()
    {
        // "hangugeo" matches only the pronounced reading; its letters still
        // map back onto the three syllables.
        const std::vector<int> pos = Search::highlightPositions(
            "한국어 노래", SearchQuery::parse("hangugeo"),
            Search::HighlightField::Title, false);
        NT_COMPARE(pos, (std::vector<int>{0, 1, 2}));
    }

    void anchorsApplyToEachFoldedForm()
    {
        // The norm carries the display fold and the sort-name fold; an anchor
        // answers against either one, never against their concatenation.
        SearchRecord r = makeRecord("The Wall", "Pink Floyd", "The Wall");
        r.titleSort = "Wall, The";
        foldRecordNorms(r);

        SearchIndex idx;
        idx.build({r});
        for (const char *query : {"title:wall$", "^title:wall", "^title:the", "title:the$"}) {
            NT_VERIFY2(idx.match(SearchQuery::parse(query), false).size() == 1, query);
            NT_VERIFY2(idx.match(SearchQuery::parse(query), true).size() == 1, query);
        }
        NT_VERIFY(idx.match(SearchQuery::parse("^title:floyd"), false).empty());
    }

    void appendGrowsIndexIncrementally()
    {
        // Streaming build: append() must extend the index without disturbing the
        // records already in it, and queries must see the appended ones.
        SearchIndex idx;
        idx.append({makeRecord("Alpha", "A", "X")});
        NT_COMPARE(idx.size(), 1);
        NT_COMPARE(idx.match(SearchQuery::parse("alpha"), false).size(), std::size_t{1});

        idx.append({makeRecord("Beta", "B", "Y"),
                    makeRecord("Gamma", "G", "Z")});
        NT_COMPARE(idx.size(), 3);
        NT_COMPARE(idx.match(SearchQuery::parse("alpha"), false).size(), std::size_t{1}); // still there
        NT_COMPARE(idx.match(SearchQuery::parse("gamma"), false).size(), std::size_t{1}); // newly visible
    }

    void highlightMapsFoldedPositionsToDisplayChars()
    {
        // Accented title, plain query: highlight the original (accented) chars.
        const std::vector<int> cafe = Search::highlightPositions(
            "Café", SearchQuery::parse("cafe"),
            Search::HighlightField::Title, false);
        NT_COMPARE(cafe, (std::vector<int>{0, 1, 2, 3}));

        // Expansion (ß->ss): both folded chars map back to the single source char.
        const std::vector<int> strasse = Search::highlightPositions(
            "Straße", SearchQuery::parse("strasse"),
            Search::HighlightField::Title, false);
        NT_COMPARE(strasse, (std::vector<int>{0, 1, 2, 3, 4, 5}));

        // A character normalization replaces highlights itself (Kelvin sign).
        const std::vector<int> kelvin = Search::highlightPositions(
            fromUcs4(U"A\u212A"), SearchQuery::parse("k"),
            Search::HighlightField::Title, false);
        NT_COMPARE(kelvin, (std::vector<int>{1}));
        const std::vector<int> vowel = Search::highlightPositions(
            fromUcs4(U"A\u1169"), SearchQuery::parse("o"),
            Search::HighlightField::Title, false);
        NT_COMPARE(vowel, (std::vector<int>{1}));

        // Romaji query highlights the underlying kana it romanizes.
        const std::vector<int> kana = Search::highlightPositions(
            "さんしん", SearchQuery::parse("shin"),
            Search::HighlightField::Title, false);
        NT_VERIFY(std::find(kana.begin(), kana.end(), 2) != kana.end()); // し
        NT_VERIFY(std::find(kana.begin(), kana.end(), 3) != kana.end()); // ん

        // Dictionary word: a romaji query bolds the underlying kanji, spread
        // across the surface (三 and 線 both lit for "sanshin").
        const std::vector<int> kanji = Search::highlightPositions(
            "三線", SearchQuery::parse("sanshin"),
            Search::HighlightField::Title, false);
        NT_COMPARE(kanji, (std::vector<int>{0, 1}));
    }

    void highlightCoversWholeCharactersInEveryScript()
    {
        // Marks and silent letters have no folded letter of their own. A mark is
        // lit with its letter, a silent letter with the letters around it.
        struct Fixture {
            const char *text;
            const char *query;
            std::vector<int> positions;
        };
        const Fixture fixtures[] = {
            {"坂本龍一", "sakamoto", {0, 1}},
            {"坂本龍一", "ryuichi", {2, 3}},
            {"王菲", "fei", {1}},
            {"佐々木 希", "佐佐木", {0, 1, 2}},
            {"さくら ひかり", "hikari", {4, 5, 6}},
            {"악단광칠", "gwang", {2}},
            {"Björk", "bjoerk", {0, 1, 2, 3, 4}},
            {"Cafe\u0301 Noir", "cafe", {0, 1, 2, 3, 4}},
            {"Cafe\u0301", "cafe", {0, 1, 2, 3, 4}},
            {"อยาก", "yak", {0, 1, 2, 3}},
            {"น้ำ ลาว", "nam", {0, 1, 2}},
            {"ลาวดวงเดือน", "duang", {3, 4, 5}},
            {"הָבָה נָגִילָה", "hava", {0, 1, 2, 3}},
        };
        for (const Fixture &fixture : fixtures) {
            NT_VERIFY2(highlightPositions(fixture.text, SearchQuery::parse(fixture.query),
                                          HighlightField::Title, false) == fixture.positions,
                       std::string(fixture.query) + " in " + fixture.text);
        }
    }

    void largeIndex_parallelScanCoversEveryRowOnce()
    {
        // Large indexes are scanned by several threads over contiguous slices.
        // Plant known matches straddling chunk boundaries (multiples of the
        // per-thread chunk) and at the first/last rows, then confirm each is
        // found exactly once: no record skipped or double-scored at a seam.
        const int N = 20000;
        std::vector<SearchRecord> recs;
        recs.reserve(static_cast<std::size_t>(N));
        for (int i = 0; i < N; ++i) {
            // Filler that never matches "zylophone"; carries its row in `date`.
            recs.push_back(makeRecord("Filler Song", "Nobody", "Misc", {}, std::to_string(i)));
        }
        std::vector<int> hitRows = {0, 1, N - 2, N - 1};
        for (int b = 2500; b < N; b += 2500) {
            hitRows.push_back(b - 1);
            hitRows.push_back(b);
            hitRows.push_back(b + 1); // straddle each likely seam
        }
        for (int row : hitRows) {
            recs[static_cast<std::size_t>(row)] = makeRecord(
                "Zylophone Dreams", "Nobody", "Misc", {}, std::to_string(row));
        }

        SearchIndex idx;
        idx.build(recs);

        for (bool fuzzy : {false, true}) {
            int total = -1;
            const auto res = idx.match(SearchQuery::parse("zylophone"), fuzzy, {}, &total);
            NT_COMPARE(total, static_cast<int>(hitRows.size()));
            NT_COMPARE(res.size(), hitRows.size());

            // Exactly the planted rows, each once (set equality catches any
            // boundary skip or duplicate).
            std::set<int> found;
            for (const auto &r : res) {
                found.insert(std::stoi(r.rec.date));
            }
            NT_COMPARE(found, (std::set<int>(hitRows.begin(), hitRows.end())));

            // Equal-score ties resolve by ascending original row, and the merge
            // must preserve that across slices.
            for (std::size_t k = 1; k < res.size(); ++k) {
                NT_VERIFY(std::stoi(res[k].rec.date) > std::stoi(res[k - 1].rec.date));
            }
        }
    }

    void batchFoldMatchesSerialFoldInOrder()
    {
        // A batch folds across threads, yet every record must carry exactly the
        // norms a serial fold gives it, at its own row: a skipped, repeated or
        // misplaced claim would leave a row unfolded, folded twice (its sort
        // reading lost), or holding another row's norms.
        const std::vector<std::string> titles = {"长发重来", "東京の夜", "악단광칠", "Sigur Rós", "Plain Title"};
        const std::vector<std::string> readings = {{}, "トウキョウノヨル", {}, "Sigur Ros", {}};
        const std::size_t count = 5000;
        std::vector<SearchRecord> raw;
        raw.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            SearchRecord r;
            r.title = titles[i % titles.size()] + ' ' + std::to_string(i);
            r.titleSort = readings[i % readings.size()];
            r.artistName = r.albumArtistName = titles[(i / 7) % titles.size()];
            r.artistSort = readings[(i / 7) % readings.size()];
            r.albumTitle = titles[(i / 3) % titles.size()];
            r.filename = r.title + ".flac";
            r.path = "/music/" + r.artistName + '/' + r.filename;
            raw.push_back(r);
        }

        std::vector<SearchRecord> serial = raw;
        StringInternPool serialPool;
        for (SearchRecord &r : serial) foldRecordNorms(r, &serialPool);
        std::vector<SearchRecord> batch = raw;
        StringInternPool batchPool;
        foldRecordBatch(batch, &batchPool);

        NT_COMPARE(batch.size(), serial.size());
        for (std::size_t i = 0; i < count; ++i) {
            const SearchRecord &b = batch[i];
            const SearchRecord &s = serial[i];
            const std::string row = std::to_string(i);
            NT_VERIFY2(b.normTitle == s.normTitle && b.normArtist == s.normArtist
                           && b.normAlbumArtist == s.normAlbumArtist && b.normAlbum == s.normAlbum
                           && b.normFilename == s.normFilename && b.normPath == s.normPath,
                       row);
            NT_VERIFY2(b.titleSort.empty() && b.artistSort.empty(), row);
        }
        NT_COMPARE(batch[0].normArtist, batch[5 * 7].normArtist);
        NT_COMPARE(batch[0].normArtist, batch[0].normAlbumArtist);
        NT_COMPARE(batchPool.size(), serialPool.size());
    }

    void batchFoldDegradesWhenThreadCreationFails()
    {
#ifndef __linux__
        NT_SKIP("pthread_create fault injection requires Linux ELF interposition");
#else
        const std::vector<std::string> titles = {"音樂觀", "뚫는", "東京の夜", "Rock Roll"};
        constexpr std::size_t count = 1600;
        std::vector<SearchRecord> raw;
        raw.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            SearchRecord r;
            r.title = titles[i % titles.size()] + ' ' + std::to_string(i);
            r.artistName = r.albumArtistName = titles[(i / 5) % titles.size()];
            r.albumTitle = titles[(i / 3) % titles.size()];
            r.filename = std::to_string(i) + ".flac";
            r.path = "/music/" + r.artistName + '/' + r.filename;
            raw.push_back(r);
        }

        std::vector<SearchRecord> serial = raw;
        StringInternPool serialPool;
        for (SearchRecord &r : serial) foldRecordNorms(r, &serialPool);

        for (const int failFrom : {1, 2}) {
            std::vector<SearchRecord> batch = raw;
            StringInternPool batchPool;
            g_pthreadAttempts.store(0, std::memory_order_relaxed);
            g_pthreadFailFrom.store(failFrom, std::memory_order_relaxed);
            g_injectThread = pthread_self();
            g_injectPthreadCreate.store(true, std::memory_order_release);
            const auto restore = nt::makeScopeGuard([] {
                g_injectPthreadCreate.store(false, std::memory_order_release);
                g_pthreadFailFrom.store(0, std::memory_order_relaxed);
            });

            foldRecordBatch(batch, &batchPool);

            const int attempts = g_pthreadAttempts.load(std::memory_order_relaxed);
            if (std::thread::hardware_concurrency() >= 4) {
                NT_VERIFY2(attempts >= failFrom, std::to_string(attempts));
            }
            NT_COMPARE(batch.size(), serial.size());
            for (std::size_t i = 0; i < count; ++i) {
                NT_COMPARE(batch[i].normTitle, serial[i].normTitle);
                NT_COMPARE(batch[i].normArtist, serial[i].normArtist);
                NT_COMPARE(batch[i].normAlbum, serial[i].normAlbum);
                NT_COMPARE(batch[i].normPath, serial[i].normPath);
            }
            NT_COMPARE(batchPool.size(), serialPool.size());
        }

        // Parallel SearchIndex::match also degrades cleanly under thread creation failure.
        std::vector<SearchRecord> many;
        many.reserve(10000);
        for (int i = 0; i < 10000; ++i) {
            many.push_back(makeRecord(i % 100 == 0 ? "Needle Track" : "Filler",
                                      "Artist", "Album",
                                      "/music/" + std::to_string(i) + ".flac"));
        }
        SearchIndex index;
        index.build(many);
        g_pthreadAttempts.store(0, std::memory_order_relaxed);
        g_pthreadFailFrom.store(2, std::memory_order_relaxed);
        g_injectThread = pthread_self();
        g_injectPthreadCreate.store(true, std::memory_order_release);
        const auto restoreMatch = nt::makeScopeGuard([] {
            g_injectPthreadCreate.store(false, std::memory_order_release);
            g_pthreadFailFrom.store(0, std::memory_order_relaxed);
        });
        int total = -1;
        const auto matched = index.match(SearchQuery::parse("needle"), false, {}, &total);
        NT_COMPARE(total, 100);
        NT_COMPARE(matched.size(), std::size_t{100});
#endif
    }

    void koreanRieulHieutLateralizationRecall()
    {
        SearchRecord ttulleun = makeRecord("뚫는", "Artist", "Album");
        SearchRecord ttulle = makeRecord("뚫네", "Artist", "Album");
        foldRecordNorms(ttulleun);
        foldRecordNorms(ttulle);

        SearchIndex idx;
        idx.build({ttulleun, ttulle});
        for (const bool fuzzy : {false, true}) {
            for (const char *query : {"ttulleun", "ttulneun", "뚫는"}) {
                const auto results = idx.match(SearchQuery::parse(query), fuzzy);
                NT_COMPARE(results.size(), std::size_t{1});
                NT_COMPARE(results.front().rec.title, std::string("뚫는"));
            }
            for (const char *query : {"ttulle", "ttulne", "뚫네"}) {
                const auto results = idx.match(SearchQuery::parse(query), fuzzy);
                NT_VERIFY2(std::any_of(results.cbegin(), results.cend(), [](const ScoredResult &r) {
                    return r.rec.title == "뚫네";
                }), query);
            }
        }
    }

    void tiedChineseSegmentationRecall()
    {
        for (const std::string &title : {std::string("音樂觀"), std::string("音乐观")}) {
            SearchRecord record = makeRecord(title, "Artist", "Album");
            foldRecordNorms(record);
            SearchIndex idx;
            idx.build({record});
            for (const bool fuzzy : {false, true}) {
                for (const char *query : {"yinyueguan", "yinleguan", "音樂觀", "音乐观"}) {
                    const auto results = idx.match(SearchQuery::parse(query), fuzzy);
                    NT_COMPARE(results.size(), std::size_t{1});
                    NT_COMPARE(results.front().rec.title, title);
                }
            }
            NT_COMPARE(highlightPositions(title, SearchQuery::parse("yinyueguan"),
                                          HighlightField::Title, false),
                       (std::vector<int>{0, 1, 2}));
        }
    }

    void escapedSpaceWholeWordPhraseMatching()
    {
        const std::vector<SearchRecord> records = {
            makeRecord("Rock Roll", "A", "X"),
            makeRecord("Hard Rock Roll", "B", "Y"),
            makeRecord("Rock Roller", "C", "Z"),
            makeRecord("rock\\ roll", "D", "W"),
        };
        SearchIndex idx;
        idx.build(records);
        const SearchQuery query = SearchQuery::parse("'rock\\ roll'");
        for (const bool fuzzy : {false, true}) {
            int total = -1;
            const auto results = idx.match(query, fuzzy, {}, &total);
            NT_COMPARE(total, 2);
            NT_COMPARE(results.size(), std::size_t{2});
            std::set<int> indices;
            for (const ScoredResult &r : results) {
                indices.insert(r.index);
                NT_COMPARE(r.score, matchSearchRecord(records[static_cast<std::size_t>(r.index)], query, fuzzy));
            }
            NT_COMPARE(indices, (std::set<int>{0, 1}));
            NT_COMPARE(matchSearchRecord(records[2], query, fuzzy), INT_MIN);
            NT_COMPARE(matchSearchRecord(records[3], query, fuzzy), INT_MIN);
        }
        NT_COMPARE(highlightPositions("Hard Rock Roll", query, HighlightField::Title, false),
                   (std::vector<int>{5, 6, 7, 8, 9, 10, 11, 12, 13}));
    }

    void totalMatchesReported()
    {
        SearchIndex idx;
        idx.build({
            makeRecord("Blue One", "A", "X"),
            makeRecord("Blue Two", "A", "X"),
            makeRecord("Green Three", "A", "X"),
        });
        int total = -1;
        const auto results = idx.match(SearchQuery::parse("blue"), false, {}, &total);
        NT_COMPARE(results.size(), std::size_t{2});
        NT_COMPARE(total, 2);
    }
};

NT_MAIN(TestSearchIndex)
