#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace Search {

// The filter of a list panel. Each of its words must occur in one of the
// fields of a row, in any order. Words and fields are compared folded, as in
// Search, so "bjork" finds Björk.
class PanelFilter {
public:
    explicit PanelFilter(std::string_view text);

    bool isEmpty() const { return m_words.empty(); }

    // Fields as displayed. Other readings, such as Tokyo for 東京, cost a few
    // microseconds for each field in such a script, so long lists leave them out.
    enum class Readings { Primary, All };
    bool matches(std::initializer_list<std::string_view> fields, Readings readings = Readings::Primary) const;

    // Fields that are folded already and hold all their readings.
    bool matchesFolded(std::initializer_list<std::string_view> fields) const;

private:
    std::vector<std::string> m_words;
};

} // namespace Search
