#pragma once

// How completely a query names a record. The scores of single terms cannot
// tell the song "River" from "River of Glass": both begin with the word.

#include "search/SearchQuery.h"

#include <cstddef>
#include <iterator>
#include <string_view>

namespace Search {

// The words of a folded text. Spaces and ASCII punctuation separate them.
class NameWords {
public:
    class Iterator {
    public:
        using value_type = std::string_view;
        using difference_type = std::ptrdiff_t;

        Iterator() = default;
        explicit Iterator(std::string_view rest) : m_rest(rest) { advance(); }
        std::string_view operator*() const { return m_word; }
        Iterator &operator++() { advance(); return *this; }
        void operator++(int) { advance(); }
        bool operator==(std::default_sentinel_t) const { return m_word.empty(); }

    private:
        void advance();
        std::string_view m_rest;
        std::string_view m_word;
    };

    explicit NameWords(std::string_view text) : m_text(text) {}
    Iterator begin() const { return Iterator(m_text); }
    std::default_sentinel_t end() const { return {}; }

private:
    std::string_view m_text;
};

// Points on top of the term scores of a record that matches the query. A title
// counts more than an artist and an artist more than an album. When the whole
// query is one of these names, the record goes before all that only hold its
// words somewhere.
int nameScore(const SearchQuery &query, std::string_view normTitle, std::string_view normArtist,
              std::string_view normAlbumArtist, std::string_view normAlbum);

} // namespace Search
