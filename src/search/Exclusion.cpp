#include "search/Exclusion.h"

#include "native/Utf8.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

namespace Search {

ExcludeMatcher::ExcludeMatcher(const ExcludeRule &rule)
    : m_scope(rule.scope)
{
    const std::string g = muzaiten::native::trimUnicode(rule.glob);
    if (g.empty()) {
        return;
    }

    std::vector<Token> tokens;
    std::string literalRun;
    const auto appendLiteralRun = [&] {
        if (!literalRun.empty()) {
            const std::string folded = Fold::foldText(literalRun);
            if (!folded.empty()) {
                tokens.push_back({TokenKind::Literal, folded});
            }
            literalRun.clear();
        }
    };

    for (const char c : g) {
        if (c == '*' || c == '?') {
            appendLiteralRun();
            // Stars in a row mean the same as one. Kept apart, the middle ones
            // would read as interior wildcards that match any song.
            if (c == '*' && !tokens.empty() && tokens.back().kind == TokenKind::Star) continue;
            tokens.push_back({c == '*' ? TokenKind::Star : TokenKind::Question, {}});
        } else {
            literalRun.push_back(c);
        }
    }
    appendLiteralRun();

    bool hasQuestion = false;
    bool hasInterior = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const TokenKind kind = tokens[i].kind;
        hasQuestion |= kind == TokenKind::Question;
        hasInterior |= kind != TokenKind::Literal && i > 0 && i + 1 < tokens.size();
    }
    hasInterior |= hasQuestion;

    if (hasInterior) {
        m_kind = Kind::Glob;
        m_tokens = std::move(tokens);
        m_valid = !m_tokens.empty();
        return;
    }

    const bool lead = !tokens.empty() && tokens.front().kind == TokenKind::Star;
    const bool trail = !tokens.empty() && tokens.back().kind == TokenKind::Star;
    const std::size_t first = lead ? 1 : 0;
    const std::size_t last = tokens.size() - (trail ? 1 : 0);
    std::string core;
    for (std::size_t i = first; i < last; ++i) {
        core += tokens[i].text;
    }

    if (core.empty()) {
        return;  // pattern was just "*": matches everything; treat as invalid/no-op
    }

    if (lead && trail) {
        m_kind = Kind::Substring;
    } else if (trail) {
        m_kind = Kind::Prefix;
    } else if (lead) {
        m_kind = Kind::Suffix;
    } else {
        m_kind = Kind::Substring;
    }
    m_needle = std::move(core);
    m_valid = true;
}

bool ExcludeMatcher::matchGlobUnanchored(std::string_view segment) const
{
    const std::size_t n = segment.size();
    const std::size_t m = m_tokens.size();
    if (m == 0) {
        return true;
    }

    const auto advanceOneCodePoint = [&](std::size_t pos) -> std::size_t {
        if (pos >= n) return n;
        char32_t cp = 0;
        return pos + muzaiten::native::decodeUtf8(segment, pos, cp);
    };

    // Norms and folded literals are already lowercased; compare directly, with
    // case-insensitive fallback for any un-folded ASCII uppercase.
    const auto matchLiteralAt = [&](std::size_t pos, std::string_view lit) -> bool {
        if (pos + lit.size() > n) {
            return false;
        }
        if (segment.substr(pos, lit.size()) == lit) {
            return true;
        }
        // Fallback if segment contains uppercase characters.
        std::size_t si = pos;
        std::size_t li = 0;
        while (li < lit.size() && si < n) {
            char32_t sc = 0;
            char32_t lc = 0;
            si += muzaiten::native::decodeUtf8(segment, si, sc);
            li += muzaiten::native::decodeUtf8(lit, li, lc);
            if (muzaiten::native::toLowerCodePoint(sc) != lc) {
                return false;
            }
        }
        return li == lit.size();
    };

    std::size_t ti = 0;
    std::size_t si = 0;
    std::size_t starTi = 0;
    std::size_t starSi = 0;

    while (ti < m) {
        const Token &tok = m_tokens[ti];
        if (tok.kind == TokenKind::Star) {
            ++ti;
            starTi = ti;
            starSi = si;
            continue;
        }
        if (tok.kind == TokenKind::Question) {
            if (si < n && segment[si] != '\n') {
                si = advanceOneCodePoint(si);
                ++ti;
                continue;
            }
        } else {
            if (matchLiteralAt(si, tok.text)) {
                si += tok.text.size();
                ++ti;
                continue;
            }
        }

        if (starSi >= n) {
            return false;
        }
        if (segment[starSi] == '\n' && starTi > 0) {
            return false;
        }
        starSi = advanceOneCodePoint(starSi);
        si = starSi;
        ti = starTi;
    }
    return true;
}

bool ExcludeMatcher::matchField(std::string_view normField) const
{
    if (normField.empty()) return false;
    switch (m_kind) {
    case Kind::Substring: return normField.find(m_needle) != std::string_view::npos;
    case Kind::Prefix:
    case Kind::Suffix:
    case Kind::Glob: {
        std::size_t start = 0;
        while (start <= normField.size()) {
            std::size_t end = normField.find(Fold::kSegmentSeparator, start);
            if (end == std::string_view::npos) end = normField.size();
            const std::string_view segment = normField.substr(start, end - start);
            const bool hit = m_kind == Kind::Prefix ? segment.starts_with(m_needle)
                           : m_kind == Kind::Suffix ? segment.ends_with(m_needle)
                                                    : matchGlobUnanchored(segment);
            if (hit) return true;
            if (end == normField.size()) break;
            start = end + 1;
        }
        return false;
    }
    }
    return false;
}

bool ExcludeMatcher::matches(const SearchRecord &rec) const
{
    if (!m_valid) return false;
    if (matchField(rec.normPath)) return true;
    if (m_scope == ExcludeScope::AnyField) {
        if (matchField(rec.normTitle))       return true;
        if (matchField(rec.normArtist))      return true;
        if (matchField(rec.normAlbumArtist)) return true;
        if (matchField(rec.normAlbum))       return true;
    }
    return false;
}

bool ExcludeMatcher::matchesUtf8(std::string_view normPath,
                                 std::string_view normTitle,
                                 std::string_view normArtist,
                                 std::string_view normAlbumArtist,
                                 std::string_view normAlbum) const
{
    if (!m_valid) return false;
    if (matchField(normPath)) return true;
    if (m_scope == ExcludeScope::AnyField) {
        if (matchField(normTitle))       return true;
        if (matchField(normArtist))      return true;
        if (matchField(normAlbumArtist)) return true;
        if (matchField(normAlbum))       return true;
    }
    return false;
}

ExclusionSet compileExcludes(const std::vector<ExcludeRule> &rules)
{
    ExclusionSet set;
    set.reserve(rules.size());
    for (const ExcludeRule &r : rules) {
        ExcludeMatcher m(r);
        if (m.isValid()) set.push_back(std::move(m));
    }
    return set;
}

} // namespace Search
