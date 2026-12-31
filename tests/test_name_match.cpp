#include "NativeTest.h"
#include "search/NameMatch.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Search;

namespace {

SearchRecord song(std::string title, std::string artist, std::string album = "Collected Songs")
{
    SearchRecord record;
    record.path = "/music/" + artist + '/' + title + ".flac";
    record.filename = title + ".flac";
    record.title = std::move(title);
    record.artistName = record.albumArtistName = std::move(artist);
    record.albumTitle = std::move(album);
    foldRecordFields(record);
    return record;
}

// The title and artist of the first result among records given in this order.
std::string firstFor(std::string_view query, std::vector<SearchRecord> records, bool fuzzy = false)
{
    SearchIndex index;
    index.build(std::move(records));
    const auto results = index.match(SearchQuery::parse(query), fuzzy);
    return results.empty() ? std::string{} : results.front().rec.title + " / " + results.front().rec.artistName;
}

std::vector<std::string> words(std::string_view text)
{
    std::vector<std::string> out;
    for (const std::string_view word : NameWords(text)) out.emplace_back(word);
    return out;
}

} // namespace

class TestNameMatch final {
public:
    NT_SUITE(TestNameMatch)
        NT_CASE(splitsNamesIntoWords)
        NT_CASE(collectsOnlyPlainWords)
        NT_CASE(putsTheExactTitleFirst)
        NT_CASE(putsTheExactTitleFirstBesideItsArtist)
        NT_CASE(prefersTheSongToItsLiveVersion)
        NT_CASE(putsAWholeNameBeforeScatteredWords)
        NT_CASE(readsOtherSpellingsOfAName)
        NT_CASE(keepsTheOrderInFuzzyMode)
        NT_CASE(addsNothingWithoutPlainWords)
    NT_END_SUITE()

    void splitsNamesIntoWords()
    {
        NT_COMPARE(words("  don't  stop (live) "), (std::vector<std::string>{"don", "t", "stop", "live"}));
        NT_COMPARE(words("東京 24/7"), (std::vector<std::string>{"東京", "24", "7"}));
        NT_VERIFY(words("...").empty());
        NT_VERIFY(words("").empty());
    }

    void collectsOnlyPlainWords()
    {
        const SearchQuery plain = SearchQuery::parse("silver road");
        NT_COMPARE(plain.nameWords, (std::vector<std::string>{"silver", "road"}));
        NT_VERIFY(plain.nameIsWholeQuery);

        const SearchQuery mixed = SearchQuery::parse("silver !live artist:velmor ^road one | two year:1999");
        NT_COMPARE(mixed.nameWords, (std::vector<std::string>{"silver"}));
        NT_VERIFY(!mixed.nameIsWholeQuery);
    }

    void putsTheExactTitleFirst()
    {
        NT_COMPARE(firstFor("river", {song("River of Glass", "Velmor Kadra"), song("Riverside", "Velmor Kadra"),
                                      song("River", "Seltas Orun")}),
                   "River / Seltas Orun");
        // Words in the typed order go before the same words turned around.
        NT_COMPARE(firstFor("silver road", {song("Road Silver", "Velmor Kadra"), song("Silver Road", "Seltas Orun")}),
                   "Silver Road / Seltas Orun");
    }

    void putsTheExactTitleFirstBesideItsArtist()
    {
        NT_COMPARE(firstFor("fire the mortems", {song("Firefly in the Road", "The Mortems"), song("Fire", "The Mortems")}),
                   "Fire / The Mortems");
        NT_COMPARE(firstFor("mortems fire the", {song("Firefly in the Road", "The Mortems"), song("Fire", "The Mortems")}),
                   "Fire / The Mortems");
    }

    void prefersTheSongToItsLiveVersion()
    {
        std::vector<SearchRecord> songs{song("Silver Road (Live)", "Velmor Kadra"), song("Silver Road", "Velmor Kadra"),
                                        song("Silver Road Again", "Velmor Kadra")};
        NT_COMPARE(firstFor("silver road", songs), "Silver Road / Velmor Kadra");
        NT_COMPARE(firstFor("silver road live", songs), "Silver Road (Live) / Velmor Kadra");
        songs.erase(songs.begin() + 1);
        std::swap(songs[0], songs[1]);
        NT_COMPARE(firstFor("silver road", songs), "Silver Road (Live) / Velmor Kadra");
    }

    void putsAWholeNameBeforeScatteredWords()
    {
        NT_COMPARE(firstFor("love harvest", {song("Love in the Harvest", "Velmor Kadra"), song("Glass", "Love Harvest")}),
                   "Glass / Love Harvest");
        NT_COMPARE(firstFor("silver road home", {song("Road Home on Silver", "Velmor Kadra"),
                                                 song("Glass", "Seltas Orun", "Silver Road Home")}),
                   "Glass / Seltas Orun");
    }

    void readsOtherSpellingsOfAName()
    {
        NT_COMPARE(firstFor("tokyo", {song("Tokyo Nights", "Velmor Kadra"), song("東京", "Seltas Orun")}),
                   "東京 / Seltas Orun");
    }

    void keepsTheOrderInFuzzyMode()
    {
        NT_COMPARE(firstFor("river", {song("River of Glass", "Velmor Kadra"), song("River", "Seltas Orun")}, true),
                   "River / Seltas Orun");
    }

    void addsNothingWithoutPlainWords()
    {
        NT_COMPARE(nameScore(SearchQuery::parse("title:river"), "river", "river", "river", "river"), 0);
        NT_COMPARE(nameScore(SearchQuery::parse("!river"), "river", "river", "river", "river"), 0);
        NT_COMPARE(nameScore(SearchQuery::parse("glass"), "river", "river", "river", "river"), 0);
    }
};

NT_MAIN(TestNameMatch)
