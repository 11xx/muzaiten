#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::scanner {

inline constexpr std::size_t kMaxExcludedDirectories = 256;
inline constexpr std::size_t kMaxExcludedDirectoryBytes = 256;

// Built-in system/trash/NAS directory exclusion patterns applied by default
// when the user has not explicitly customized scan.excludedDirectories.
[[nodiscard]] std::vector<std::string> defaultExcludedDirectories();

// Trims ASCII whitespace, strips leading/trailing '/', collapses repeated '/',
// rejects empty, control-character, or oversized (>256 B) entries, deduplicates
// while preserving order, and caps the result at kMaxExcludedDirectories entries.
[[nodiscard]] std::vector<std::string> normalizeExcludedDirectories(const std::vector<std::string> &raw);

// Pure C++20 directory exclusion matcher used by DirectoryWalker.
// Patterns without '/' match directory basenames (e.g. ".Trash-*").
// Patterns containing '/' match root-relative paths with '/' separators (e.g. "archive/old", "*/temp").
class DirectoryExclusionMatcher final {
public:
    DirectoryExclusionMatcher() = default;
    explicit DirectoryExclusionMatcher(const std::vector<std::string> &patterns);

    [[nodiscard]] bool empty() const noexcept
    {
        return m_basenamePatterns.empty() && m_relPathPatterns.empty();
    }

    [[nodiscard]] bool matches(std::string_view dirName, std::string_view relPath) const noexcept;

private:
    std::vector<std::string> m_basenamePatterns;
    std::vector<std::string> m_relPathPatterns;
};

} // namespace muzaiten::scanner
