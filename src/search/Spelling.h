#pragma once

// Finds the words somebody most likely meant when a query matches nothing.

#include "search/SearchQuery.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Search {

class SearchIndex;

struct SpellingFix {
    std::string text;  // the whole query with the changed words, ready to be typed
    SearchQuery query;
};

// Holds the words of one index and compares typed words with them. The list is
// read from the index when a correction is first needed and again after the
// index has changed.
class Spelling {
public:
    // Asks finds() for one query after another, the closest first, and returns
    // the first that matches something. Words marked as exact, excluded or
    // anchored, alternatives, paths and numbers stay as they were typed.
    std::optional<SpellingFix> fix(const SearchIndex &index, const SearchQuery &query,
                                   std::function_ref<bool(const SearchQuery &)> finds);

    void clear();

private:
    struct Word {
        std::uint32_t offset = 0;
        std::uint32_t length = 0;
        std::uint32_t uses = 0;
        std::uint64_t mask = 0;
    };
    struct Candidate {
        int cost = 0;
        std::uint32_t uses = 0;
        std::string_view text;
    };

    void read(const SearchIndex &index);
    std::string_view textOf(const Word &word) const;
    std::vector<Candidate> closest(std::string_view typed, bool unfinished) const;
    bool holds(std::string_view typed) const;

    bool m_read = false;
    std::uint64_t m_generation = 0;
    int m_records = 0;
    std::string m_texts;
    std::vector<Word> m_words;
};

} // namespace Search
