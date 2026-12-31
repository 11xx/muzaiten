#include "search/PanelFilter.h"

#include "native/Utf8.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace Search {

PanelFilter::PanelFilter(std::string_view text)
{
    std::size_t start = 0;
    const auto take = [&](std::size_t end) {
        if (end == start) return;
        if (std::string word = Fold::foldText(text.substr(start, end - start)); !word.empty()) {
            m_words.push_back(std::move(word));
        }
    };
    for (std::size_t at = 0; at < text.size();) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(text, at, cp);
        if (muzaiten::native::isUnicodeSpace(cp)) {
            take(at);
            start = at + step;
        }
        at += step;
    }
    take(text.size());
}

bool PanelFilter::matchesFolded(std::initializer_list<std::string_view> fields) const
{
    return std::ranges::all_of(m_words, [&](const std::string &word) {
        return std::ranges::any_of(fields, [&](std::string_view field) { return field.contains(word); });
    });
}

bool PanelFilter::matches(std::initializer_list<std::string_view> fields, Readings readings) const
{
    if (m_words.empty()) return true;
    const auto holdsAll = [&](auto fold) {
        std::string row;
        for (const std::string_view field : fields) {
            row += fold(field);
            row.push_back(Fold::kSegmentSeparator);
        }
        return matchesFolded({row});
    };
    if (holdsAll([](std::string_view field) { return Fold::foldText(field); })) return true;
    if (readings == Readings::Primary) return false;
    const bool ascii = std::ranges::all_of(fields, [](std::string_view field) {
        return std::ranges::all_of(field, [](char c) { return static_cast<unsigned char>(c) < 0x80u; });
    });
    return !ascii && holdsAll([](std::string_view field) { return Fold::foldSegments(field); });
}

} // namespace Search
