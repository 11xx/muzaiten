#include "NativeTest.h"
#include "search/SearchIndex.h"
#include "search/SearchMatcher.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace Search;

namespace {

std::vector<std::string> splitUtf8Codepoints(std::string_view s)
{
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) len = s.size() - i;
        out.emplace_back(s.substr(i, len));
        i += len;
    }
    return out;
}

std::string trimAscii(std::string_view s)
{
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    std::size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return std::string(s.substr(start, end - start));
}

std::string joinCodepoints(const std::vector<std::string> &cps, std::size_t start, std::size_t count)
{
    std::string out;
    const std::size_t end = std::min(cps.size(), start + count);
    for (std::size_t i = start; i < end; ++i) {
        out += cps[i];
    }
    return out;
}

} // namespace

class SearchMatcherBoundsTest final {
public:
    NT_SUITE(SearchMatcherBoundsTest)
        NT_CASE(masksAndIndex)
        NT_CASE(rankedPruning)
    NT_END_SUITE()

    void masksAndIndex()
    {
        std::vector<SearchRecord> records;
        const std::vector<std::string> artists = {"amber river", "Борис Гребенщиков",
                                                  "Їжак Єнот", "東京 雨",
                                                  "alpha.beta", "résumé echo"};
        const std::vector<std::string> titles = {"ab", "blue moon",
                                                 "a/b + c", "Москва night",
                                                 "星の歌", "green 42"};
        for (int i = 0; i < 2600; ++i) {
            SearchRecord rec;
            rec.title = titles[static_cast<std::size_t>(i) % titles.size()] + " " + std::to_string(i);
            rec.artistName = artists[static_cast<std::size_t>(i / 3) % artists.size()];
            rec.albumArtistName = artists[static_cast<std::size_t>(i / 5) % artists.size()];
            rec.albumTitle = titles[static_cast<std::size_t>(i / 7) % titles.size()];
            rec.filename = std::to_string(i) + "-ab.flac";
            rec.path = "/music/" + rec.artistName + "/" + rec.filename;
            if (i % 11 == 0) rec.titleSort = "other reading";
            if (i % 13 == 0) rec.artistSort = "ukrainian reading";
            foldRecordNorms(rec);
            records.push_back(std::move(rec));
        }
        // A match across separate readings must not pass fuzzy membership.
        SearchRecord split;
        split.title = "a";
        split.titleSort = "b";
        foldRecordNorms(split);
        records.push_back(split);

        std::vector<std::string> queries = {
            "ab", "^ab", "'ab", "!ab", "ab$", "a", "4", "title:ab", "artist:ї",
            "album:blue", "path:music", "file:ab", "albumartist:river",
            "ab river", "a !river", "title:ab$", "title:ab artist:river",
            "'ab'", "'blue'", "!'ab'", "^'blue'", "'moon'$", "'music'",
            "'a'", "ab | river", "!ab | moon", "title:ab | artist:river",
            "'4' | ab$", "blue | 'night' !river"};
        std::mt19937 rng(20260927);
        for (int i = 0; i < 140; ++i) {
            const auto &rec = records[static_cast<std::size_t>(rng() % records.size())];
            const std::array<std::string_view, 4> fields = {
                rec.normTitle, rec.normArtist, rec.normAlbum, rec.normPath};
            std::string_view field = fields[static_cast<std::size_t>(rng() % fields.size())];
            const auto sep = field.find(Fold::kSegmentSeparator);
            if (sep != std::string_view::npos) {
                field = field.substr(0, sep);
            }
            const auto cps = splitUtf8Codepoints(field);
            if (cps.empty()) continue;
            const std::size_t start = static_cast<std::size_t>(rng() % cps.size());
            const std::size_t len = 1 + static_cast<std::size_t>(rng() % 5);
            std::string part = trimAscii(joinCodepoints(cps, start, len));
            if (part.empty()) continue;
            queries.push_back(part);
            auto partCps = splitUtf8Codepoints(part);
            if (partCps.size() > 2) {
                partCps.erase(partCps.begin() + 1);
                queries.push_back(joinCodepoints(partCps, 0, partCps.size()));
            }
        }
        SearchIndex built, appended, rebuilt;
        built.build(records);
        for (std::size_t i = 0; i < records.size(); i += 73) {
            const std::size_t end = std::min(records.size(), i + 73);
            appended.append(std::vector<SearchRecord>(records.begin() + static_cast<std::ptrdiff_t>(i),
                                                      records.begin() + static_cast<std::ptrdiff_t>(end)));
        }
        rebuilt.build(std::vector<SearchRecord>(records.begin(), records.begin() + 2));
        rebuilt.clear();
        rebuilt.build(records);
        for (const std::string &text : queries) {
            const SearchQuery query = SearchQuery::parse(text);
            const auto termMasks = termCharacterMasks(query);
            for (bool fuzzy : {false, true}) {
                for (const SearchRecord &rec : records) {
                    const auto masks = recordNormMasks(rec);
                    bool exact = false;
                    const int bound = matchSearchRecordBound(rec, masks, query, termMasks, fuzzy, &exact);
                    const int truth = matchSearchRecord(rec, query, fuzzy);
                    NT_COMPARE(bound == INT_MIN, truth == INT_MIN);
                    if (truth != INT_MIN) {
                        NT_VERIFY2(bound >= truth, text);
                        if (exact) NT_COMPARE(bound, truth);
                    }
                    NT_COMPARE(scoreSearchRecord(rec, masks, query, termMasks, fuzzy), truth);
                }
                int builtCount = 0, appendCount = 0, rebuildCount = 0;
                const auto a = built.match(query, fuzzy, {}, &builtCount);
                const auto b = appended.match(query, fuzzy, {}, &appendCount);
                const auto c = rebuilt.match(query, fuzzy, {}, &rebuildCount);
                NT_COMPARE(appendCount, builtCount);
                NT_COMPARE(rebuildCount, builtCount);
                NT_COMPARE(b.size(), a.size());
                NT_COMPARE(c.size(), a.size());
                for (std::size_t i = 0; i < a.size(); ++i) {
                    NT_COMPARE(b[i].index, a[i].index);
                    NT_COMPARE(c[i].index, a[i].index);
                    NT_COMPARE(b[i].score, a[i].score);
                    NT_COMPARE(c[i].score, a[i].score);
                }
            }
        }
        SearchRecord longRecord;
        longRecord.title = std::string(1'048'577, 'a');
        foldRecordNorms(longRecord);
        const SearchQuery longQuery = SearchQuery::parse(longRecord.title);
        const auto longMasks = recordNormMasks(longRecord);
        const auto longTermMasks = termCharacterMasks(longQuery);
        bool longExact = false;
        const int longBound = matchSearchRecordBound(longRecord, longMasks, longQuery,
                                                     longTermMasks, true, &longExact);
        const int longScore = matchSearchRecord(longRecord, longQuery, true);
        NT_VERIFY(longScore != INT_MIN);
        NT_VERIFY(longBound >= longScore);
        NT_COMPARE(scoreSearchRecord(longRecord, longMasks, longQuery, longTermMasks, true), longScore);
        NT_VERIFY((normCharacterMask(split.normTitle) & (std::uint64_t{1} << 63)) != 0);
    }

    void rankedPruning()
    {
        std::vector<SearchRecord> records;
        records.reserve(42000);
        for (int i = 0; i < 42000; ++i) {
            SearchRecord rec;
            rec.title = i % 7 == 0 ? "silver comet live" : "silver comet";
            rec.artistName = i % 5 == 0 ? "quiet harbor" : "quiet river";
            rec.albumTitle = "collection";
            rec.filename = std::to_string(i) + ".flac";
            rec.path = i % 11 == 0 ? "/excluded/" + rec.filename
                                   : "/music/" + rec.filename;
            foldRecordNorms(rec);
            records.push_back(std::move(rec));
        }
        SearchIndex index;
        index.build(records);
        const ExclusionSet excluded = compileExcludes({{"*/excluded/*", ExcludeScope::Path}});
        const std::vector<std::string> queries = {"silver", "sver", "title:silver", "!absent", "nothingmatches"};
        for (const std::string &text : queries) {
            const SearchQuery query = SearchQuery::parse(text);
            for (bool fuzzy : {false, true}) {
                for (bool useExclusion : {false, true}) {
                    const ExclusionSet &excludes = useExclusion ? excluded : ExclusionSet{};
                    struct Expected { int index; int score; };
                    std::vector<Expected> expected;
                    for (std::size_t i = 0; i < records.size(); ++i) {
                        bool skip = false;
                        for (const ExcludeMatcher &ex : excludes) {
                            if (ex.matches(records[i])) { skip = true; break; }
                        }
                        if (skip) continue;
                        const int score = matchSearchRecord(records[i], query, fuzzy);
                        if (score != INT_MIN) expected.push_back({static_cast<int>(i), score});
                    }
                    std::sort(expected.begin(), expected.end(), [](const Expected &a, const Expected &b) {
                        return a.score != b.score ? a.score > b.score : a.index < b.index;
                    });
                    int total = -1;
                    const auto actual = index.match(query, fuzzy, excludes, &total);
                    NT_COMPARE(total, static_cast<int>(expected.size()));
                    const int retained = std::min(static_cast<int>(expected.size()), kMaxResults);
                    NT_COMPARE(static_cast<int>(actual.size()), retained);
                    for (int i = 0; i < retained; ++i) {
                        NT_COMPARE(actual[static_cast<std::size_t>(i)].index, expected[static_cast<std::size_t>(i)].index);
                        NT_COMPARE(actual[static_cast<std::size_t>(i)].score, expected[static_cast<std::size_t>(i)].score);
                    }
                }
            }
        }
    }
};

NT_MAIN(SearchMatcherBoundsTest)
