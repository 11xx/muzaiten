#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace muzaiten::scanner {

inline constexpr std::size_t kMaxExcludedDirectories = 256;
inline constexpr std::size_t kMaxExcludedDirectoryBytes = 256;

namespace detail {

inline bool isAsciiWhitespace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

inline bool isJsonWhitespace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool hasControlOrNul(std::string_view s) noexcept
{
    for (const char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f) return true;
    }
    return false;
}

// Bytes of the UTF-8 character that starts at index, so that a wildcard never
// stops inside an accented or non-Latin character.
inline std::size_t characterBytes(std::string_view text, std::size_t index) noexcept
{
    std::size_t bytes = 1;
    while (index + bytes < text.size() && (static_cast<unsigned char>(text[index + bytes]) & 0xc0) == 0x80) ++bytes;
    return bytes;
}

// Iterative wildcard glob matcher supporting '*' and '?'.
// When slashBlocksWildcard is true, '*' and '?' do not match '/'.
inline bool globMatch(std::string_view pattern, std::string_view text, bool slashBlocksWildcard) noexcept
{
    std::size_t pi = 0;
    std::size_t ti = 0;
    std::size_t starPi = std::string_view::npos;
    std::size_t starTi = 0;

    while (ti < text.size()) {
        if (pi < pattern.size() && pattern[pi] == '*') {
            starPi = pi++;
            starTi = ti;
        } else if (pi < pattern.size() && pattern[pi] == '?'
                   && (!slashBlocksWildcard || text[ti] != '/')) {
            ++pi;
            ti += characterBytes(text, ti);
        } else if (pi < pattern.size() && pattern[pi] == text[ti]) {
            ++pi;
            ++ti;
        } else if (starPi != std::string_view::npos) {
            if (slashBlocksWildcard && text[starTi] == '/') {
                return false;
            }
            starTi += characterBytes(text, starTi);
            ti = starTi;
            pi = starPi + 1;
        } else {
            return false;
        }
    }

    while (pi < pattern.size() && pattern[pi] == '*') {
        ++pi;
    }
    return pi == pattern.size();
}

inline void appendUtf8CodePoint(std::string &out, std::uint32_t cp)
{
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

inline bool parseHex4(std::string_view s, std::size_t pos, std::uint16_t &out) noexcept
{
    if (pos + 4 > s.size()) return false;
    std::uint16_t val = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const char ch = s[pos + i];
        std::uint16_t nib = 0;
        if (ch >= '0' && ch <= '9') nib = static_cast<std::uint16_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') nib = static_cast<std::uint16_t>(10 + (ch - 'a'));
        else if (ch >= 'A' && ch <= 'F') nib = static_cast<std::uint16_t>(10 + (ch - 'A'));
        else return false;
        val = static_cast<std::uint16_t>((val << 4) | nib);
    }
    out = val;
    return true;
}

inline std::string_view stripTrailingSlashes(std::string_view path) noexcept
{
    while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
    }
    return path;
}

} // namespace detail

// Built-in system/trash/NAS directory exclusion patterns applied by default
// when the user has not explicitly customized scan.excludedDirectories.
[[nodiscard]] inline std::vector<std::string> defaultExcludedDirectories()
{
    return {
        ".Trash",
        ".Trash-*",
        ".trash",
        ".Trashes",
        "$RECYCLE.BIN",
        "System Volume Information",
        "@eaDir",
        "#recycle",
        ".Spotlight-V100",
        ".fseventsd",
        "lost+found",
    };
}

// Trims ASCII whitespace, strips leading/trailing '/', collapses repeated '/',
// rejects empty, control-character, or oversized (>256 B) entries, deduplicates
// while preserving order, and caps the result at kMaxExcludedDirectories entries.
[[nodiscard]] inline std::vector<std::string> normalizeExcludedDirectories(const std::vector<std::string> &raw)
{
    std::vector<std::string> out;
    out.reserve(std::min(raw.size(), kMaxExcludedDirectories));
    std::unordered_set<std::string> seen;
    seen.reserve(std::min(raw.size(), kMaxExcludedDirectories));

    for (const std::string &entry : raw) {
        if (out.size() >= kMaxExcludedDirectories) break;

        std::size_t start = 0;
        std::size_t end = entry.size();
        while (start < end && detail::isAsciiWhitespace(entry[start])) ++start;
        while (end > start && detail::isAsciiWhitespace(entry[end - 1])) --end;
        if (start >= end) continue;

        const std::string_view trimmed(entry.data() + start, end - start);
        if (detail::hasControlOrNul(trimmed)) continue;

        std::size_t slashStart = 0;
        std::size_t slashEnd = trimmed.size();
        while (slashStart < slashEnd && trimmed[slashStart] == '/') ++slashStart;
        while (slashEnd > slashStart && trimmed[slashEnd - 1] == '/') --slashEnd;
        if (slashStart >= slashEnd) {
            continue;
        }

        const std::string_view core = trimmed.substr(slashStart, slashEnd - slashStart);
        std::string normalized;
        normalized.reserve(core.size());
        bool prevSlash = false;
        for (const char c : core) {
            if (c == '/') {
                if (!prevSlash) normalized.push_back('/');
                prevSlash = true;
            } else {
                normalized.push_back(c);
                prevSlash = false;
            }
        }
        if (normalized.empty() || normalized.size() > kMaxExcludedDirectoryBytes) continue;
        if (seen.insert(normalized).second) {
            out.push_back(std::move(normalized));
        }
    }
    return out;
}

// Pure C++20 directory exclusion matcher used by DirectoryWalker, ScanPipeline,
// and read-time visibility filters.
// Patterns without '/' match directory basenames (e.g. ".Trash-*").
// Patterns containing '/' match root-relative paths with '/' separators (e.g. "archive/old", "*/temp").
class DirectoryExclusionMatcher final {
public:
    DirectoryExclusionMatcher() = default;
    explicit DirectoryExclusionMatcher(const std::vector<std::string> &patterns)
    {
        for (std::string &pattern : normalizeExcludedDirectories(patterns)) {
            if (pattern.find('/') != std::string::npos) {
                m_relPathPatterns.push_back(std::move(pattern));
            } else {
                m_basenamePatterns.push_back(std::move(pattern));
            }
        }
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_basenamePatterns.empty() && m_relPathPatterns.empty();
    }

    [[nodiscard]] bool matches(std::string_view dirName, std::string_view relPath) const noexcept
    {
        for (const std::string &pattern : m_basenamePatterns) {
            if (detail::globMatch(pattern, dirName, /*slashBlocksWildcard=*/false)) {
                return true;
            }
        }
        if (!relPath.empty()) {
            for (const std::string &pattern : m_relPathPatterns) {
                if (detail::globMatch(pattern, relPath, /*slashBlocksWildcard=*/true)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Walks every directory component of a root-relative path (excluding the
    // final filename component when isFile is true), testing each
    // (componentName, accumulatedRelDir) against both basename and relPath patterns.
    [[nodiscard]] bool matchesPathUnderRoot(std::string_view relPath, bool isFile) const
    {
        if (empty()) return false;
        while (!relPath.empty() && relPath.front() == '/') {
            relPath.remove_prefix(1);
        }
        if (relPath.empty()) return false;

        std::string_view dirPart = relPath;
        if (isFile) {
            const std::size_t lastSlash = dirPart.rfind('/');
            if (lastSlash == std::string_view::npos) {
                return false;
            }
            dirPart = dirPart.substr(0, lastSlash);
        }
        while (!dirPart.empty() && dirPart.back() == '/') {
            dirPart.remove_suffix(1);
        }
        if (dirPart.empty()) return false;

        const bool hasRepeatedSlash = dirPart.find("//") != std::string_view::npos;
        std::string normalizedAccum;
        if (hasRepeatedSlash) normalizedAccum.reserve(dirPart.size());

        std::size_t pos = 0;
        while (pos < dirPart.size()) {
            while (pos < dirPart.size() && dirPart[pos] == '/') ++pos;
            if (pos >= dirPart.size()) break;
            const std::size_t nextSlash = dirPart.find('/', pos);
            const std::size_t end = nextSlash == std::string_view::npos ? dirPart.size() : nextSlash;
            const std::string_view comp = dirPart.substr(pos, end - pos);
            std::string_view accum;
            if (hasRepeatedSlash) {
                if (!normalizedAccum.empty()) normalizedAccum.push_back('/');
                normalizedAccum.append(comp);
                accum = normalizedAccum;
            } else {
                accum = dirPart.substr(0, end);
            }
            if (matches(comp, accum)) {
                return true;
            }
            pos = end;
        }
        return false;
    }

    // Tests an absolute path against the exclusion rules. When roots is present
    // and contains a path prefix of absPath, matches root-relative directory
    // components (including slash-qualified patterns). Otherwise falls back to
    // testing directory basenames against basename-only patterns.
    [[nodiscard]] bool matchesAbsolutePath(std::string_view absPath,
                                           const std::optional<std::vector<std::string>> &roots,
                                           bool isFile = true) const
    {
        if (empty() || absPath.empty()) return false;

        if (roots && !roots->empty()) {
            bool matchedAnyRoot = false;
            for (const std::string &rawRoot : *roots) {
                if (rawRoot.empty()) continue;
                const std::string_view normRoot = detail::stripTrailingSlashes(rawRoot);
                if (normRoot == "/") {
                    if (absPath.front() == '/') {
                        matchedAnyRoot = true;
                        if (matchesPathUnderRoot(absPath.substr(1), isFile)) {
                            return true;
                        }
                    }
                    continue;
                }
                if (absPath.size() > normRoot.size()
                    && absPath.starts_with(normRoot)
                    && absPath[normRoot.size()] == '/') {
                    matchedAnyRoot = true;
                    if (matchesPathUnderRoot(absPath.substr(normRoot.size() + 1), isFile)) {
                        return true;
                    }
                } else if (!isFile && detail::stripTrailingSlashes(absPath) == normRoot) {
                    matchedAnyRoot = true;
                }
            }
            if (matchedAnyRoot) return false;
        }

        if (m_basenamePatterns.empty()) return false;
        std::string_view dirPart = absPath;
        if (isFile) {
            const std::size_t lastSlash = dirPart.rfind('/');
            if (lastSlash == std::string_view::npos) return false;
            dirPart = dirPart.substr(0, lastSlash);
        }
        std::size_t pos = 0;
        while (pos < dirPart.size()) {
            while (pos < dirPart.size() && dirPart[pos] == '/') ++pos;
            if (pos >= dirPart.size()) break;
            const std::size_t nextSlash = dirPart.find('/', pos);
            const std::size_t end = nextSlash == std::string_view::npos ? dirPart.size() : nextSlash;
            const std::string_view comp = dirPart.substr(pos, end - pos);
            if (matches(comp, {})) {
                return true;
            }
            pos = end;
        }
        return false;
    }

    // Produces a deterministic canonical key suitable for cache and digest
    // comparison. Normalized patterns contain no control bytes (< 0x20), so
    // joining sorted patterns with ASCII unit separator (0x1F) is injective.
    [[nodiscard]] static std::string canonicalKey(const std::vector<std::string> &patterns)
    {
        std::vector<std::string> normalized = normalizeExcludedDirectories(patterns);
        std::sort(normalized.begin(), normalized.end());
        std::string key;
        std::size_t total = normalized.empty() ? 0 : normalized.size() - 1;
        for (const std::string &p : normalized) total += p.size();
        key.reserve(total);
        for (std::size_t i = 0; i < normalized.size(); ++i) {
            if (i > 0) key.push_back('\x1F');
            key.append(normalized[i]);
        }
        return key;
    }

    // Parses a JSON array of strings (including "[]" for an explicit empty
    // override) and normalizes it. Returns defaultExcludedDirectories() when
    // rawJson is empty or not a valid JSON string array.
    [[nodiscard]] static std::vector<std::string> parseJsonArrayOrDefaults(std::string_view rawJson)
    {
        if (rawJson.empty()) {
            return defaultExcludedDirectories();
        }
        std::size_t pos = 0;
        const auto skipWs = [&] {
            while (pos < rawJson.size() && detail::isJsonWhitespace(rawJson[pos])) ++pos;
        };
        skipWs();
        if (pos >= rawJson.size() || rawJson[pos] != '[') {
            return defaultExcludedDirectories();
        }
        ++pos;
        skipWs();
        if (pos < rawJson.size() && rawJson[pos] == ']') {
            ++pos;
            skipWs();
            if (pos == rawJson.size()) {
                return {};
            }
            return defaultExcludedDirectories();
        }

        std::vector<std::string> parsed;
        for (;;) {
            skipWs();
            if (pos >= rawJson.size() || rawJson[pos] != '"') {
                return defaultExcludedDirectories();
            }
            ++pos;
            std::string item;
            bool closed = false;
            while (pos < rawJson.size()) {
                const char ch = rawJson[pos++];
                if (ch == '"') {
                    closed = true;
                    break;
                }
                if (static_cast<unsigned char>(ch) < 0x20) {
                    return defaultExcludedDirectories();
                }
                if (ch != '\\') {
                    item.push_back(ch);
                    continue;
                }
                if (pos >= rawJson.size()) {
                    return defaultExcludedDirectories();
                }
                const char esc = rawJson[pos++];
                switch (esc) {
                case '"':  item.push_back('"'); break;
                case '\\': item.push_back('\\'); break;
                case '/':  item.push_back('/'); break;
                case 'b':  item.push_back('\b'); break;
                case 'f':  item.push_back('\f'); break;
                case 'n':  item.push_back('\n'); break;
                case 'r':  item.push_back('\r'); break;
                case 't':  item.push_back('\t'); break;
                case 'u': {
                    std::uint16_t u1 = 0;
                    if (!detail::parseHex4(rawJson, pos, u1)) {
                        return defaultExcludedDirectories();
                    }
                    pos += 4;
                    std::uint32_t cp = u1;
                    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                        std::uint16_t u2 = 0;
                        if (pos + 6 > rawJson.size() || rawJson[pos] != '\\' || rawJson[pos + 1] != 'u'
                            || !detail::parseHex4(rawJson, pos + 2, u2)
                            || u2 < 0xDC00u || u2 > 0xDFFFu) {
                            return defaultExcludedDirectories();
                        }
                        pos += 6;
                        cp = 0x10000u + ((static_cast<std::uint32_t>(u1 - 0xD800u) << 10)
                                         | static_cast<std::uint32_t>(u2 - 0xDC00u));
                    } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                        return defaultExcludedDirectories();
                    }
                    detail::appendUtf8CodePoint(item, cp);
                    break;
                }
                default:
                    return defaultExcludedDirectories();
                }
            }
            if (!closed) {
                return defaultExcludedDirectories();
            }
            parsed.push_back(std::move(item));
            skipWs();
            if (pos >= rawJson.size()) {
                return defaultExcludedDirectories();
            }
            if (rawJson[pos] == ',') {
                ++pos;
                continue;
            }
            if (rawJson[pos] == ']') {
                ++pos;
                skipWs();
                if (pos == rawJson.size()) {
                    return normalizeExcludedDirectories(parsed);
                }
                return defaultExcludedDirectories();
            }
            return defaultExcludedDirectories();
        }
    }

private:
    std::vector<std::string> m_basenamePatterns;
    std::vector<std::string> m_relPathPatterns;
};

} // namespace muzaiten::scanner
