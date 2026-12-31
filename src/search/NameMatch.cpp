#include "search/NameMatch.h"

#include "search/fold/Fold.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <span>
#include <string>

namespace Search {

namespace {

bool separatesWords(char c)
{
    const auto byte = static_cast<unsigned char>(c);
    return byte < 0x80u && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9');
}

struct FieldPoints {
    int whole;    // for each word of a query that is exactly this name
    int complete; // for a name whose every letter was typed, less in proportion
    int inOrder;  // for each word of a name typed word by word somewhere in the query
};
constexpr FieldPoints kTitlePoints{600, 300, 20};
constexpr FieldPoints kArtistPoints{550, 200, 12};
constexpr FieldPoints kAlbumPoints{500, 80, 6};
constexpr std::size_t kMaxOrderedWords = 5;
constexpr int kAdditionPoints = 5; // what a name loses for an untyped "(Live)" or "[Remaster]"

bool holdsInOrder(std::span<const std::string> query, std::string_view name)
{
    for (std::size_t start = 0; start < query.size(); ++start) {
        std::size_t at = start;
        auto word = NameWords(name).begin();
        while (word != std::default_sentinel && at < query.size() && query[at] == *word) {
            ++word;
            ++at;
        }
        if (word == std::default_sentinel) return true;
    }
    return false;
}

int scoreName(const SearchQuery &query, std::string_view name, const FieldPoints &points)
{
    std::size_t letters = 0;
    std::size_t typed = 0;
    std::size_t words = 0;
    bool everyWordTyped = true;
    for (const std::string_view word : NameWords(name)) {
        std::size_t longest = 0;
        for (const std::string &wanted : query.nameWords) {
            if (wanted.size() > longest && word.starts_with(wanted)) longest = wanted.size();
        }
        ++words;
        letters += word.size();
        typed += longest;
        everyWordTyped = everyWordTyped && longest == word.size();
    }
    if (typed == 0) return 0;
    int score = static_cast<int>(static_cast<std::size_t>(points.complete) * typed / letters);
    if (everyWordTyped && holdsInOrder(query.nameWords, name)) {
        score += points.inOrder * static_cast<int>(std::min(words, kMaxOrderedWords));
        if (query.nameIsWholeQuery && words == query.nameWords.size()) {
            const std::int64_t whole = static_cast<std::int64_t>(words) * points.whole;
            score += static_cast<int>(std::min<std::int64_t>(whole, INT_MAX / 8));
        }
    }
    return score;
}

int scoreField(const SearchQuery &query, std::string_view norm, const FieldPoints &points)
{
    int best = 0;
    for (std::size_t start = 0; start <= norm.size();) {
        const std::size_t end = std::min(norm.find(Fold::kSegmentSeparator, start), norm.size());
        const std::string_view name = norm.substr(start, end - start);
        best = std::max(best, scoreName(query, name, points));
        // "River (Live)" and "River [Remaster]" are still called River.
        const std::size_t addition = name.find_first_of("([");
        if (addition != std::string_view::npos && addition > 0) {
            best = std::max(best, scoreName(query, name.substr(0, addition), points) - kAdditionPoints);
        }
        start = end + 1;
    }
    return best;
}

} // namespace

void NameWords::Iterator::advance()
{
    std::size_t start = 0;
    while (start < m_rest.size() && separatesWords(m_rest[start])) ++start;
    std::size_t end = start;
    while (end < m_rest.size() && !separatesWords(m_rest[end])) ++end;
    m_word = m_rest.substr(start, end - start);
    m_rest.remove_prefix(end);
}

int nameScore(const SearchQuery &query, std::string_view normTitle, std::string_view normArtist,
              std::string_view normAlbumArtist, std::string_view normAlbum)
{
    if (query.nameWords.empty()) return 0;
    const int artist = scoreField(query, normArtist, kArtistPoints);
    const int albumArtist = normAlbumArtist == normArtist ? artist : scoreField(query, normAlbumArtist, kArtistPoints);
    const int title = scoreField(query, normTitle, kTitlePoints);
    const int album = scoreField(query, normAlbum, kAlbumPoints);
    return title + std::max(artist, albumArtist) + album;
}

} // namespace Search
