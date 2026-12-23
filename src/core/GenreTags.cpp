#include "core/GenreTags.h"

#include "native/Utf8.h"

#include <unordered_set>

namespace GenreTags {

namespace {

bool isAsciiSpace(char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

std::string simplifyWhitespace(std::string_view input)
{
    std::string out;
    out.reserve(input.size());
    bool inSpace = true;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        bool space = isAsciiSpace(static_cast<char>(c));
        std::size_t step = 1;
        if (!space && c == 0xC2u && i + 1 < input.size() && static_cast<unsigned char>(input[i + 1]) == 0xA0u) {
            space = true;
            step = 2;
        }
        if (space) {
            if (!inSpace) {
                out.push_back(' ');
                inSpace = true;
            }
            i += step - 1;
        } else {
            out.push_back(input[i]);
            inSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

} // namespace

std::string folded(std::string_view genre)
{
    return muzaiten::native::caseFold(simplifyWhitespace(genre));
}

std::string canonical(const std::string &foldedValue, const std::unordered_map<std::string, std::string> &aliases)
{
    const auto it = aliases.find(foldedValue);
    return it != aliases.end() ? it->second : foldedValue;
}

std::vector<std::string> fromMetadata(const MetadataBlob::FullMetadata &metadata)
{
    std::vector<std::string> genres;

    const auto it = metadata.tags.find("GENRE");
    if (it == metadata.tags.end()) {
        return genres;
    }

    // Some taggers pack multiple genres into a single tag value separated by
    // ';', ',', '/', '|' or NUL, on top of GENRE itself being a repeatable tag.
    const auto isGenreSep = [](char ch) noexcept {
        return ch == ';' || ch == ',' || ch == '/' || ch == '|' || ch == '\0';
    };

    std::unordered_set<std::string> seenFolded;
    for (const std::string &value : it->second) {
        std::size_t start = 0;
        const std::size_t n = value.size();
        while (start <= n) {
            std::size_t end = start;
            while (end < n && !isGenreSep(value[end])) {
                ++end;
            }
            std::string trimmed = simplifyWhitespace(std::string_view(value).substr(start, end - start));
            start = end + 1;
            if (trimmed.empty()) {
                continue;
            }
            std::string key = folded(trimmed);
            if (!seenFolded.insert(std::move(key)).second) {
                continue;
            }
            genres.push_back(std::move(trimmed));
        }
    }
    return genres;
}

bool isNonGenre(std::string_view foldedValue)
{
    // Tagger placeholders, not genres: seen in the wild standing in for an
    // absent GENRE tag rather than the tag being left empty. Keeping this list
    // here (instead of, say, an empty-string check) is deliberate: it is the
    // one place the "junk genre" vocabulary is allowed to grow.
    static const std::unordered_set<std::string_view> nonGenres = {
        "other",
        "unknown",
        "misc",
        "none",
        "undefined",
        "no genre",
        "unclassifiable",
        "various",
        "genre",
    };
    return nonGenres.contains(foldedValue);
}

std::vector<std::string> informative(const std::vector<std::string> &foldedGenres)
{
    std::vector<std::string> result;
    result.reserve(foldedGenres.size());
    for (const std::string &genre : foldedGenres) {
        if (!isNonGenre(genre)) {
            result.push_back(genre);
        }
    }
    return result;
}

} // namespace GenreTags
