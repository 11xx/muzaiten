#include "NativeTest.h"
#include "search/NarrowingCache.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Search;

namespace {

std::string asciiLower(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

SearchRecord record(std::string_view title, std::string_view path)
{
    SearchRecord r;
    r.title = std::string(title);
    r.path = std::string(path);
    const auto slash = path.rfind('/');
    r.filename = std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
    r.normTitle = asciiLower(title);
    r.normPath = asciiLower(path);
    r.normFilename = asciiLower(r.filename);
    return r;
}

} // namespace

class TestNarrowingCache final {
public:
    NT_SUITE(TestNarrowingCache)
        NT_CASE(queryRule)
        NT_CASE(orGroupParity)
        NT_CASE(slashLeavesComponentMatching)
        NT_CASE(cancelMidScan)
        NT_CASE(freshParity)
    NT_END_SUITE()

    void queryRule()
    {
        const auto check = [](const char *before, const char *after, bool expected) {
            NT_COMPARE(narrows(SearchQuery::parse(before), SearchQuery::parse(after)), expected);
        };
        check("blue", "blues", true);
        check("blues", "blue", false);
        check("blue", "blue miles", true);
        check("blue", "blue !live", true);
        check("!blue", "!blues", false);
        check("blue$", "blues$", false);
        check("^blue", "^blues", true);
        check("artist", "artist:", false);
        check("blue miles", "blues milesd", false);
        check("year:2000", "year:2001", false);
        check("title:\"blue", "title:\"blues", true);
        check("title:blue", "title:\"blue\"", true);
        check("blue", "'blue", false);
        check("'blue", "'blues", true);
        check("ab", "ab/", false);
        check("ab/", "ab/c", true);
        // A new alternative widens its group; a growing alternative narrows it.
        check("blue", "blue |", true);
        check("blue |", "blue | r", false);
        check("blue | r", "blue | ro", true);
        check("blue | r", "blue | r miles", true);
        check("blue r", "blue | r", false);
        // A longer whole word is a different word.
        check("'blue'", "'blues'", false);
        check("'blue", "'blue'", false);
    }

    // Typing an OR group keeps the cached run equal to a fresh scan: the
    // alternative appended after `|` must not be read as a narrowing conjunct.
    void orGroupParity()
    {
        SearchIndex index;
        index.build({record("Blue Moon", "/music/blue.ogg"),
                     record("Red Sky", "/music/red.ogg"),
                     record("Other", "/music/other.ogg")});
        for (const bool fuzzy : {false, true}) {
            NarrowingCache cache;
            for (const std::string &text : {std::string("blue"), std::string("blue |"),
                                            std::string("blue | r"), std::string("blue | re"),
                                            std::string("blue | red")}) {
                const SearchQuery query = SearchQuery::parse(text);
                int cached = -1, fresh = -1;
                cache.run(index, query, fuzzy, {}, 0, &cached);
                index.match(query, fuzzy, {}, &fresh);
                NT_COMPARE(cached, fresh);
            }
            int total = -1;
            cache.run(index, SearchQuery::parse("blue | red"), fuzzy, {}, 0, &total);
            NT_COMPARE(total, 2);
        }
    }

    // A fuzzy term gaining '/' leaves per-folder path matching for the whole
    // path, which can match more: the cached run must not reuse candidates.
    void slashLeavesComponentMatching()
    {
        SearchIndex index;
        index.build({record("", "/a/b/zzz.bin")});
        for (const std::string &slashed : {std::string("ab/"), std::string("ab\xef\xbc\x8f")}) {
            NarrowingCache cache;
            int total = -1;
            cache.run(index, SearchQuery::parse("ab"), true, {}, 0, &total);
            NT_COMPARE(total, 0);
            int cached = -1, fresh = -1;
            cache.run(index, SearchQuery::parse(slashed), true, {}, 0, &cached);
            index.match(SearchQuery::parse(slashed), true, {}, &fresh);
            NT_COMPARE(fresh, 1);
            NT_COMPARE(cached, fresh);
        }
    }

    // Cancelling in the middle of a multi-worker scan leaves no partial state:
    // the next query equals a fresh scan.
    void cancelMidScan()
    {
        std::vector<SearchRecord> records;
        for (int i = 0; i < 42000; ++i) {
            records.push_back(record("blue " + std::to_string(i), "/music/" + std::to_string(i) + ".ogg"));
        }
        SearchIndex index;
        index.build(records);
        NarrowingCache cache;
        std::atomic<int> polls{0};
        int total = -1;
        const auto cancelled = cache.run(index, SearchQuery::parse("blu"), false, {}, 0,
                                         &total, [&] { return ++polls > 8; });
        NT_VERIFY(polls > 8);
        NT_VERIFY(cancelled.empty());
        NT_COMPARE(total, 0);
        int cachedTotal = -1, freshTotal = -1;
        const auto cachedRun = cache.run(index, SearchQuery::parse("blue"), false, {}, 0, &cachedTotal);
        const auto fresh = index.match(SearchQuery::parse("blue"), false, {}, &freshTotal);
        NT_COMPARE(cachedTotal, freshTotal);
        NT_COMPARE(cachedRun.size(), fresh.size());
        for (std::size_t i = 0; i < fresh.size(); ++i) NT_COMPARE(cachedRun[i].index, fresh[i].index);
    }

    void freshParity()
    {
        SearchIndex index;
        index.build({record("Blue Moon", "/music/blue.ogg"),
                     record("Blues Night", "/music/blues.ogg"),
                     record("Other", "/music/other.ogg")});
        NarrowingCache cache;
        ExclusionSet excludes;
        std::uint64_t version = 0;
        const auto check = [&](const char *text, bool fuzzy, const std::function<bool()> &cancelled = {}) {
            const SearchQuery q = SearchQuery::parse(text);
            int cachedTotal = -1, freshTotal = -1;
            const auto cached = cache.run(index, q, fuzzy, excludes, version, &cachedTotal, cancelled);
            if (cancelled && cancelled()) {
                NT_COMPARE(cachedTotal, 0);
                NT_VERIFY(cached.empty());
                return;
            }
            const auto fresh = index.match(q, fuzzy, excludes, &freshTotal);
            NT_COMPARE(cachedTotal, freshTotal);
            NT_COMPARE(cached.size(), fresh.size());
            for (std::size_t i = 0; i < fresh.size(); ++i) {
                NT_COMPARE(cached[i].index, fresh[i].index);
                NT_COMPARE(cached[i].score, fresh[i].score);
            }
        };
        for (bool fuzzy : {false, true}) {
            for (const char *query : {"b", "bl", "blu", "blue"}) check(query, fuzzy);
        }
        check("b", false);
        check("bm", true);
        check("blue", true);
        index.append({record("Bluest Day", "/music/bluest.ogg")});
        check("blues", true);
        check("bluest", false);
        excludes = compileExcludes({{"*bluest*", ExcludeScope::AnyField}});
        ++version;
        check("bluest d", false);
        excludes.clear();
        ++version;
        check("bluest da", false);
        index.clear();
        index.build({record("Bluest Dawn", "/music/dawn.ogg")});
        check("bluest da", false);
        check("bluest daw", false, [] { return true; });
        check("bluest dawn", false);

        // A background refresh moves a staging index into place; its records
        // must be scanned even though the query only narrowed.
        check("blu", false);
        SearchIndex staging;
        staging.append({record("Blue Train", "/music/train.ogg")});
        staging.append({record("Bluebird", "/music/bird.ogg")});
        index = std::move(staging);
        staging.clear();
        check("blue", false);
    }
};

NT_MAIN(TestNarrowingCache)
