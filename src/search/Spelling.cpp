#include "search/Spelling.h"

#include "native/Utf8.h"
#include "search/SearchIndex.h"
#include "search/SearchMatcher.h"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cstddef>
#include <unordered_map>
#include <utility>

namespace Search {

namespace {

constexpr std::size_t kShortestTyped = 4;    // a slip in a shorter word leaves too little to go by
constexpr std::size_t kTwoSlips = 8;         // the length from which two slips are allowed
constexpr std::size_t kLongestWord = 32;
constexpr std::size_t kMaxWords = 1'000'000;
constexpr std::size_t kCandidates = 8;       // for each typed word
constexpr int kMaxAttempts = 24;             // searches for one correction

constexpr int kSlipCost = 4;
constexpr int kFirstLetterCost = 2;          // people rarely miss the first letter
constexpr int kUnfinishedCost = 1;

bool isPlainAscii(std::string_view text)
{
    return std::ranges::all_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x80u; });
}

bool isEdge(char c)
{
    return static_cast<unsigned char>(c) < 0x80u && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9');
}

std::string_view withoutEdges(std::string_view word)
{
    while (!word.empty() && isEdge(word.front())) word.remove_prefix(1);
    while (!word.empty() && isEdge(word.back())) word.remove_suffix(1);
    return word;
}

struct Distance {
    int whole = INT_MAX; // to the whole word
    int start = INT_MAX; // to the closest beginning of it
};

// The number of letters replaced, added, left out or swapped with a neighbour.
// Both texts are at most kLongestWord bytes long.
Distance distance(std::string_view typed, std::string_view word)
{
    using Row = std::array<int, kLongestWord + 1>;
    Row beforePrevious{};
    Row previous{};
    Row current{};
    const std::size_t width = typed.size();
    for (std::size_t j = 0; j <= width; ++j) previous[j] = static_cast<int>(j);
    Distance out{INT_MAX, previous[width]};
    for (std::size_t i = 1; i <= word.size(); ++i) {
        current[0] = static_cast<int>(i);
        for (std::size_t j = 1; j <= width; ++j) {
            const bool same = word[i - 1] == typed[j - 1];
            int best = std::min({previous[j] + 1, current[j - 1] + 1, previous[j - 1] + (same ? 0 : 1)});
            if (i > 1 && j > 1 && word[i - 1] == typed[j - 2] && word[i - 2] == typed[j - 1]) {
                best = std::min(best, beforePrevious[j - 2] + 1);
            }
            current[j] = best;
        }
        out.start = std::min(out.start, current[width]);
        beforePrevious = previous;
        previous = current;
    }
    out.whole = previous[width];
    return out;
}

bool mayChange(const SearchQuery &query, std::size_t t)
{
    const Term &term = query.terms[t];
    const bool inNames = term.kind == TermKind::FreeText || term.kind == TermKind::TitleText
        || term.kind == TermKind::ArtistText || term.kind == TermKind::AlbumArtistText
        || term.kind == TermKind::AlbumText;
    const bool alternative = term.orWithPrevious
        || (t + 1 < query.terms.size() && query.terms[t + 1].orWithPrevious);
    return inNames && !alternative && !term.negate && !term.prefixAnchor && !term.suffixAnchor
        && !term.forceExact && !term.wordBoundary && term.text.size() >= kShortestTyped
        && term.text.size() < kLongestWord && isPlainAscii(term.text)
        && term.text.find_first_of(" /\"\\") == std::string::npos;
}

// A term as it would be typed again.
std::string typedAgain(const Term &term)
{
    if (term.rawText.find('"') != std::string::npos) return term.rawText;
    std::string out;
    for (const char c : term.rawText) {
        if (c == ' ') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

} // namespace

void Spelling::clear()
{
    m_read = false;
    m_texts = {};
    m_words = {};
}

std::string_view Spelling::textOf(const Word &word) const
{
    return std::string_view(m_texts).substr(word.offset, word.length);
}

void Spelling::read(const SearchIndex &index)
{
    if (m_read && m_generation == index.generation() && m_records == index.size()) return;
    clear();
    std::unordered_map<std::string_view, std::uint32_t> uses;
    std::string_view lastArtist;
    std::string_view lastAlbum;
    const auto collect = [&](std::string_view norm) {
        for (std::size_t start = 0; start < norm.size();) {
            const std::size_t end = std::min(norm.find_first_of(" \x1F", start), norm.size());
            const std::string_view word = withoutEdges(norm.substr(start, end - start));
            start = end + 1;
            if (word.size() < kShortestTyped - 1 || word.size() > kLongestWord || !isPlainAscii(word)) continue;
            if (uses.size() < kMaxWords) ++uses[word];
            else if (const auto known = uses.find(word); known != uses.end()) ++known->second;
        }
    };
    // Neighbouring songs share an artist and an album, so those count once for
    // each run. The views point into the index, which does not change meanwhile.
    index.visitNames([&](std::string_view title, std::string_view artist, std::string_view albumArtist,
                         std::string_view album) {
        collect(title);
        if (artist != lastArtist) collect(lastArtist = artist);
        if (albumArtist != artist) collect(albumArtist);
        if (album != lastAlbum) collect(lastAlbum = album);
    });
    std::size_t bytes = 0;
    for (const auto &[word, count] : uses) bytes += word.size();
    m_texts.reserve(bytes);
    m_words.reserve(uses.size());
    for (const auto &[word, count] : uses) {
        m_words.push_back({static_cast<std::uint32_t>(m_texts.size()), static_cast<std::uint32_t>(word.size()), count,
                           normCharacterMask(word)});
        m_texts += word;
    }
    m_generation = index.generation();
    m_records = index.size();
    m_read = true;
}

bool Spelling::holds(std::string_view typed) const
{
    const std::uint64_t mask = normCharacterMask(typed);
    return std::ranges::any_of(m_words, [&](const Word &word) {
        return (word.mask & mask) == mask && textOf(word).find(typed) != std::string_view::npos;
    });
}

std::vector<Spelling::Candidate> Spelling::closest(std::string_view typed, bool unfinished) const
{
    const int allowed = typed.size() >= kTwoSlips ? 2 : 1;
    const std::uint64_t mask = normCharacterMask(typed);
    std::vector<Candidate> out;
    for (const Word &word : m_words) {
        const auto lengths = static_cast<std::ptrdiff_t>(word.length) - static_cast<std::ptrdiff_t>(typed.size());
        if (lengths < -allowed || (lengths > allowed && !unfinished)) continue;
        // Each typed letter that the word lacks takes a slip of its own.
        if (std::popcount(mask & ~word.mask) > allowed) continue;
        const std::string_view text = textOf(word);
        const Distance slips = distance(typed, text);
        const bool whole = slips.whole <= allowed;
        if (!whole && !(unfinished && slips.start <= allowed)) continue;
        const int cost = (whole ? slips.whole * kSlipCost : slips.start * kSlipCost + kUnfinishedCost)
            + (typed.front() != text.front() ? kFirstLetterCost : 0);
        if (cost > 0) out.push_back({cost, word.uses, text});
    }
    const std::size_t kept = std::min(out.size(), kCandidates);
    std::ranges::partial_sort(out, out.begin() + static_cast<std::ptrdiff_t>(kept),
                              [](const Candidate &a, const Candidate &b) {
        if (a.cost != b.cost) return a.cost < b.cost;
        if (a.uses != b.uses) return a.uses > b.uses;
        return a.text < b.text;
    });
    out.resize(kept);
    return out;
}

std::optional<SpellingFix> Spelling::fix(const SearchIndex &index, const SearchQuery &query,
                                         std::function_ref<bool(const SearchQuery &)> finds)
{
    std::vector<std::size_t> changeable;
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        if (mayChange(query, t)) changeable.push_back(t);
    }
    if (changeable.empty()) return std::nullopt;
    read(index);

    using Choice = std::pair<std::size_t, Candidate>; // the term and what to put there
    const auto candidatesFor = [&](std::size_t t) {
        return closest(query.terms[t].text, t + 1 == query.terms.size());
    };
    int attempts = 0;
    const auto attempt = [&](const std::vector<Choice> &choices) -> std::optional<SpellingFix> {
        ++attempts;
        SpellingFix out;
        for (std::size_t t = 0; t < query.terms.size(); ++t) {
            if (t > 0) out.text += query.terms[t].orWithPrevious ? " | " : " ";
            const auto chosen = std::ranges::find(choices, t, &Choice::first);
            if (chosen == choices.end()) {
                out.text += typedAgain(query.terms[t]);
                continue;
            }
            const std::string &raw = query.terms[t].rawText;
            if (query.terms[t].kind != TermKind::FreeText) out.text += raw.substr(0, raw.find(':') + 1);
            out.text += chosen->second.text;
        }
        out.query = SearchQuery::parse(out.text);
        if (!finds(out.query)) return std::nullopt;
        return out;
    };

    // Words that occur nowhere must be wrong. Change all of them together, in
    // the order of what the changes cost.
    std::vector<std::vector<Candidate>> options;
    std::vector<std::size_t> wrong;
    for (const std::size_t t : changeable) {
        if (holds(query.terms[t].text)) continue;
        options.push_back(candidatesFor(t));
        wrong.push_back(t);
        if (options.back().empty()) return std::nullopt;
    }
    if (!wrong.empty()) {
        std::vector<std::vector<std::size_t>> combinations{{}};
        for (std::size_t w = 0; w < wrong.size(); ++w) {
            std::vector<std::vector<std::size_t>> longer;
            for (const auto &combination : combinations) {
                for (std::size_t c = 0; c < options[w].size(); ++c) {
                    longer.push_back(combination);
                    longer.back().push_back(c);
                }
            }
            const auto cost = [&](const std::vector<std::size_t> &combination) {
                int sum = 0;
                for (std::size_t i = 0; i < combination.size(); ++i) sum += options[i][combination[i]].cost;
                return sum;
            };
            std::ranges::stable_sort(longer, {}, cost);
            if (longer.size() > static_cast<std::size_t>(kMaxAttempts)) longer.resize(kMaxAttempts);
            combinations = std::move(longer);
        }
        for (const auto &combination : combinations) {
            std::vector<Choice> choices;
            for (std::size_t w = 0; w < wrong.size(); ++w) choices.push_back({wrong[w], options[w][combination[w]]});
            if (auto found = attempt(choices)) return found;
        }
        return std::nullopt;
    }

    // Every word occurs somewhere, only never together. Change one of them by
    // one slip, since it is less likely to be wrong.
    std::vector<Choice> single;
    for (const std::size_t t : changeable) {
        for (const Candidate &candidate : candidatesFor(t)) {
            if (candidate.cost <= kSlipCost + kFirstLetterCost) single.push_back({t, candidate});
        }
    }
    std::ranges::stable_sort(single, {}, [](const Choice &choice) { return choice.second.cost; });
    for (const Choice &choice : single) {
        if (attempts == kMaxAttempts) break;
        if (auto found = attempt({choice})) return found;
    }
    return std::nullopt;
}

} // namespace Search
