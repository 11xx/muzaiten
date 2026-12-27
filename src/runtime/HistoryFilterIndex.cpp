#include "runtime/HistoryFilterIndex.h"

#include "native/Utf8.h"

#include <cstring>
#include <initializer_list>
#include <utility>

void HistoryFilterIndex::add(std::int64_t row, std::string_view title, std::string_view artist, std::string_view album)
{
    for (const auto field : {title, artist, album}) {
        m_text += muzaiten::native::foldForContains(field);
        m_text += separator;
    }
    m_ends.push_back(m_text.size());
    m_rows.push_back(row);
}

void HistoryFilterIndex::finish(Stamp stamp, std::optional<std::string> titleStamp)
{
    m_text.shrink_to_fit();
    m_ends.shrink_to_fit();
    m_rows.shrink_to_fit();
    m_stamp = std::move(stamp);
    m_titleStamp = std::move(titleStamp);
}

std::optional<std::vector<std::int64_t>> HistoryFilterIndex::matches(std::string_view text) const
{
    const std::string needle = muzaiten::native::foldForContains(text);
    if (needle.find(separator) != std::string::npos) return std::nullopt;
    if (needle.empty()) return m_rows;

    std::vector<std::int64_t> found;
    std::size_t row = 0;
    std::size_t from = 0;
    while (from < m_text.size()) {
        const void *hit = ::memmem(m_text.data() + from, m_text.size() - from, needle.data(), needle.size());
        if (!hit) break;
        const auto position = static_cast<std::size_t>(static_cast<const char *>(hit) - m_text.data());
        while (m_ends[row] <= position) ++row;
        found.push_back(m_rows[row]);
        from = m_ends[row];
        ++row;
    }
    return found;
}
