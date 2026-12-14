#include "scanner/DirectoryExclusion.h"

#include <unordered_set>

namespace muzaiten::scanner {
namespace {

bool isAsciiWhitespace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

bool hasControlOrNul(std::string_view s) noexcept
{
    for (const char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f) return true;
    }
    return false;
}

// Iterative wildcard glob matcher supporting '*' and '?'.
// When slashBlocksWildcard is true, '*' and '?' do not match '/'.
bool globMatch(std::string_view pattern, std::string_view text, bool slashBlocksWildcard) noexcept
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
            ++ti;
        } else if (pi < pattern.size() && pattern[pi] == text[ti]) {
            ++pi;
            ++ti;
        } else if (starPi != std::string_view::npos) {
            if (slashBlocksWildcard && text[starTi] == '/') {
                return false;
            }
            ++starTi;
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

} // namespace

std::vector<std::string> defaultExcludedDirectories()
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

std::vector<std::string> normalizeExcludedDirectories(const std::vector<std::string> &raw)
{
    std::vector<std::string> out;
    out.reserve(std::min(raw.size(), kMaxExcludedDirectories));
    std::unordered_set<std::string> seen;
    seen.reserve(std::min(raw.size(), kMaxExcludedDirectories));

    for (const std::string &entry : raw) {
        if (out.size() >= kMaxExcludedDirectories) break;

        std::size_t start = 0;
        std::size_t end = entry.size();
        while (start < end && isAsciiWhitespace(entry[start])) ++start;
        while (end > start && isAsciiWhitespace(entry[end - 1])) --end;
        if (start >= end) continue;

        const std::string_view trimmed(entry.data() + start, end - start);
        if (hasControlOrNul(trimmed)) continue;

        std::size_t slashStart = 0;
        std::size_t slashEnd = trimmed.size();
        while (slashStart < slashEnd && trimmed[slashStart] == '/') ++slashStart;
        while (slashEnd > slashStart && trimmed[slashEnd - 1] == '/') --slashEnd;
        if (slashStart >= slashEnd) {
            // Pattern consisted purely of '/'.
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

DirectoryExclusionMatcher::DirectoryExclusionMatcher(const std::vector<std::string> &patterns)
{
    for (std::string &pattern : normalizeExcludedDirectories(patterns)) {
        if (pattern.find('/') != std::string::npos) {
            m_relPathPatterns.push_back(std::move(pattern));
        } else {
            m_basenamePatterns.push_back(std::move(pattern));
        }
    }
}

bool DirectoryExclusionMatcher::matches(std::string_view dirName, std::string_view relPath) const noexcept
{
    for (const std::string &pattern : m_basenamePatterns) {
        if (globMatch(pattern, dirName, /*slashBlocksWildcard=*/false)) {
            return true;
        }
    }
    if (!relPath.empty()) {
        for (const std::string &pattern : m_relPathPatterns) {
            if (globMatch(pattern, relPath, /*slashBlocksWildcard=*/true)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace muzaiten::scanner
