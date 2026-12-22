#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

// Strict RFC 3629 UTF-8 validation (rejects overlong sequences, UTF-16
// surrogates, code points above U+10FFFF, and truncated sequences).
[[nodiscard]] bool isValidUtf8(std::string_view text) noexcept;

// Unicode NFC normalization via libutf8proc.
[[nodiscard]] std::string normalizeNfc(std::string_view text);

// Unicode case folding with NFC composition via libutf8proc.
[[nodiscard]] std::string caseFold(std::string_view text);

// ASCII-only lowercase conversion (non-ASCII bytes preserved unchanged).
[[nodiscard]] std::string toLowerAscii(std::string_view text);

// Trims leading and trailing ASCII whitespace.
[[nodiscard]] std::string_view trim(std::string_view text) noexcept;

[[nodiscard]] std::vector<std::string_view> split(
    std::string_view text,
    char delimiter,
    bool keepEmpty = true);

[[nodiscard]] std::vector<std::string_view> split(
    std::string_view text,
    std::string_view delimiter,
    bool keepEmpty = true);

[[nodiscard]] bool startsWith(std::string_view text, std::string_view prefix) noexcept;
[[nodiscard]] bool endsWith(std::string_view text, std::string_view suffix) noexcept;

// Case-insensitive substring search (fast ASCII path, full Unicode caseFold
// fallback when non-ASCII bytes are present).
[[nodiscard]] bool containsCaseInsensitive(std::string_view haystack, std::string_view needle);

} // namespace muzaiten::native
