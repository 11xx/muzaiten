#pragma once

// Result exclusion: glob patterns that keep matching records out of displayed
// results. GUI searches still check their query matches for the hidden count;
// excluded records never consume the displayed result cap.

#include <string>
#include <string_view>
#include <vector>

namespace Search {

struct SearchRecord;

enum class ExcludeScope {
    Path,      // match the file path / directory only
    AnyField,  // match path + title + artist + album-artist + album
};

struct ExcludeRule {
    std::string  glob;
    ExcludeScope scope = ExcludeScope::Path;

    bool operator==(const ExcludeRule &) const = default;
};

class ExcludeMatcher {
public:
    explicit ExcludeMatcher(const ExcludeRule &rule);

    // True if the record should be excluded from results.
    bool matches(const SearchRecord &rec) const;
    bool matchesUtf8(std::string_view normPath,
                     std::string_view normTitle,
                     std::string_view normArtist,
                     std::string_view normAlbumArtist,
                     std::string_view normAlbum) const;

    bool isValid() const { return m_valid; }

private:
    enum class Kind { Substring, Prefix, Suffix, Glob };
    enum class TokenKind { Literal, Star, Question };
    struct Token {
        TokenKind kind;
        std::string text;
    };

    bool matchField(std::string_view normField) const;
    bool matchGlobUnanchored(std::string_view segment) const;

    ExcludeScope        m_scope = ExcludeScope::Path;
    Kind                m_kind  = Kind::Substring;
    std::string         m_needle;   // folded UTF-8, for substring/prefix/suffix
    std::vector<Token>  m_tokens;   // folded UTF-8, for Kind::Glob
    bool                m_valid = false;
};

using ExclusionSet = std::vector<ExcludeMatcher>;

ExclusionSet compileExcludes(const std::vector<ExcludeRule> &rules);

} // namespace Search
