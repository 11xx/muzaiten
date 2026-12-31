#include "NativeTest.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/Spelling.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Search;

namespace {

SearchRecord song(std::string title, std::string artist, std::string album)
{
    SearchRecord record;
    record.path = "/music/" + std::to_string(title.size()) + '/' + title + ".flac";
    record.filename = title + ".flac";
    record.title = std::move(title);
    record.artistName = record.albumArtistName = std::move(artist);
    record.albumTitle = std::move(album);
    foldRecordFields(record);
    return record;
}

SearchIndex library()
{
    SearchIndex index;
    index.build({song("River", "Velmor Kadra", "Silver Road"), song("Rider", "Seltas Orun", "Constellation"),
                 song("Rivers of Glass", "Velmor Kadra", "Silver Road"), song("Don't Wait", "Seltas Orun", "Constellation"),
                 song("Ночь", "Björn Åsk", "東京")});
    return index;
}

} // namespace

class TestSpelling final {
public:
    NT_SUITE(TestSpelling)
        NT_CASE(undoesEachKindOfSlip)
        NT_CASE(usesTheOtherWordsToChoose)
        NT_CASE(finishesTheLastWord)
        NT_CASE(changesFieldsAndKeepsTheRest)
        NT_CASE(changesOneOfTwoKnownWords)
        NT_CASE(worksOnFoldedText)
        NT_CASE(leavesDeliberateTermsAlone)
        NT_CASE(givesUpWhenNothingIsClose)
        NT_CASE(readsTheIndexAgainAfterAChange)
        NT_CASE(aFixCanBeTypedAgain)
    NT_END_SUITE()

    static std::string fixed(const SearchIndex &index, std::string_view typed)
    {
        Spelling spelling;
        const auto fix = spelling.fix(index, SearchQuery::parse(typed), [&](const SearchQuery &query) {
            return !index.match(query, false).empty();
        });
        return fix ? fix->text : std::string{};
    }

    void undoesEachKindOfSlip()
    {
        const SearchIndex index = library();
        NT_COMPARE(fixed(index, "rover"), std::string("river"));      // replaced
        NT_COMPARE(fixed(index, "velor kadra"), std::string("velmor kadra")); // left out
        NT_COMPARE(fixed(index, "sillver"), std::string("silver"));   // doubled
        NT_COMPARE(fixed(index, "vlemor"), std::string("velmor"));    // swapped
        NT_COMPARE(fixed(index, "dont"), std::string("don't"));
        NT_COMPARE(fixed(index, "consttelation"), std::string("constellation")); // two slips in a long word
    }

    void usesTheOtherWordsToChoose()
    {
        const SearchIndex index = library();
        // "rier" is one letter from both titles.
        NT_COMPARE(fixed(index, "rier velmor"), std::string("river velmor"));
        NT_COMPARE(fixed(index, "rier seltas"), std::string("rider seltas"));
        NT_COMPARE(fixed(index, "rier vlemor"), std::string("river velmor"));
    }

    void finishesTheLastWord()
    {
        const SearchIndex index = library();
        NT_COMPARE(fixed(index, "conts"), std::string("constellation"));
        // Only the last word may be unfinished.
        NT_COMPARE(fixed(index, "conts rider"), std::string());
    }

    void changesFieldsAndKeepsTheRest()
    {
        const SearchIndex index = library();
        NT_COMPARE(fixed(index, "artist:vlemor !live"), std::string("artist:velmor !live"));
        NT_COMPARE(fixed(index, "album:silvre river"), std::string("album:silver river"));
    }

    void changesOneOfTwoKnownWords()
    {
        // Both words occur, never in one song.
        NT_COMPARE(fixed(library(), "rider velmor"), std::string("river velmor"));
    }

    void worksOnFoldedText()
    {
        const SearchIndex index = library();
        NT_COMPARE(fixed(index, "bjron"), std::string("bjorn"));
        NT_COMPARE(fixed(index, "tokoy"), std::string("tokyo"));
    }

    void leavesDeliberateTermsAlone()
    {
        const SearchIndex index = library();
        for (const std::string_view typed : {"'rover", "'rover'", "^rover", "rover$", "path:rover", "rover | hills",
                                             "year:2050", "rvr", "", "!river !rider !don't !ночь"}) {
            NT_COMPARE(fixed(index, typed), std::string());
        }
    }

    void givesUpWhenNothingIsClose()
    {
        const SearchIndex index = library();
        NT_COMPARE(fixed(index, "kaleidoscope"), std::string());
        NT_COMPARE(fixed(index, "rover kaleidoscope"), std::string());
        NT_COMPARE(fixed(SearchIndex{}, "rover"), std::string());
    }

    void readsTheIndexAgainAfterAChange()
    {
        SearchIndex index = library();
        Spelling spelling;
        const auto finds = [&](const SearchQuery &query) { return !index.match(query, false).empty(); };
        NT_VERIFY(!spelling.fix(index, SearchQuery::parse("haevst"), finds));
        index.append({song("Harvest", "Velmor Kadra", "Silver Road")});
        const auto fix = spelling.fix(index, SearchQuery::parse("havrest"), finds);
        NT_VERIFY(fix.has_value());
        NT_COMPARE(fix->text, std::string("harvest"));
    }

    void aFixCanBeTypedAgain()
    {
        const SearchIndex index = library();
        const std::string text = fixed(index, "album:silver\\ road vlemor");
        NT_COMPARE(text, std::string("album:silver\\ road velmor"));
        NT_VERIFY(!index.match(SearchQuery::parse(text), false).empty());
    }
};

NT_MAIN(TestSpelling)
