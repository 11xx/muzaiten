#include "FuzzTarget.h"

#include "native/Utf8.h"
#include "search/SearchIndex.h"
#include "search/SearchMatcher.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <string>

namespace {

std::ptrdiff_t codePoints(std::string_view text)
{
    std::ptrdiff_t count = 0;
    char32_t decoded = 0;
    for (std::size_t at = 0; at < text.size(); at += muzaiten::native::decodeUtf8(text, at, decoded)) ++count;
    return count;
}

}

// Splits the input at newlines into a query, a title, an artist and a path.
// The index search skips records with character masks and bounds. The plain
// matcher defines what it has to find.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    if (size == 0) return 0;
    const bool fuzzy = (data[0] & 1) != 0;
    std::string_view rest = fuzz::text(data + 1, size - 1);
    const auto field = [&rest] {
        const auto end = std::min(rest.find('\n'), rest.size());
        const std::string part(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
        return part;
    };
    const Search::SearchQuery query = Search::SearchQuery::parse(field());
    Search::SearchRecord record;
    record.title = field();
    record.artistName = field();
    record.path = field();
    record.filename = record.path.substr(record.path.rfind('/') + 1);

    const auto folded = Search::Fold::fold(record.title);
    fuzz::require(folded.text == Search::Fold::foldText(record.title), "both primary folds agree");
    fuzz::require(static_cast<std::ptrdiff_t>(folded.srcIndex.size()) == codePoints(folded.text),
        "each folded character has a source");

    Search::foldRecordNorms(record);
    const int plain = Search::matchSearchRecord(record, query, fuzzy);
    const auto masks = Search::recordNormMasks(record);
    const auto terms = Search::termCharacterMasks(query);
    const int scored = Search::scoreSearchRecord(record, masks, query, terms, fuzzy);
    fuzz::require(scored == plain, "the fast matcher scores like the plain one");
    bool exact = false;
    const int bound = Search::matchSearchRecordBound(record, masks, query, terms, fuzzy, &exact);
    fuzz::require(plain < 0 || bound >= plain, "a bound never hides a match");
    fuzz::require(!exact || bound == plain, "an exact bound is the score");

    const auto length = codePoints(record.title);
    for (const int at : Search::highlightPositions(record.title, query, Search::HighlightField::Title, fuzzy))
        fuzz::require(at >= 0 && at < length, "a highlight lies inside the text");
    return 0;
}
