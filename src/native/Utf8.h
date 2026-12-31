#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

// Strict RFC 3629 UTF-8 validation (rejects overlong sequences, UTF-16
// surrogates, code points above U+10FFFF, and truncated sequences).
[[nodiscard]] bool isValidUtf8(std::string_view text) noexcept;

// Strictly validates UTF-8 and decodes to UTF-16 without stripping any initial
// U+FEFF byte order mark or embedded NUL bytes. Returns std::nullopt on any
// invalid UTF-8 sequence.
[[nodiscard]] std::optional<std::u16string> utf8ToUtf16Strict(std::string_view text);

// Decodes one UTF-8 code point starting at offset; invalid bytes yield U+FFFD
// and advance by 1 byte. Returns the number of bytes consumed (0 at end).
[[nodiscard]] size_t decodeUtf8(std::string_view text, size_t offset, char32_t &cp) noexcept;

// Appends a Unicode scalar value encoded as UTF-8 (invalid surrogates or
// out-of-range values are encoded as U+FFFD).
void appendUtf8(std::string &out, char32_t cp);

// Counts decoded UTF-8 code points (invalid bytes count as one U+FFFD each).
[[nodiscard]] size_t countUtf8CodePoints(std::string_view text) noexcept;

// Lossy UTF-8 <-> UTF-16 conversions (invalid sequences map to U+FFFD).
[[nodiscard]] std::u16string utf8ToUtf16Lossy(std::string_view text);
[[nodiscard]] std::string utf16ToUtf8(std::u16string_view text);

// Unicode properties via libutf8proc (with ASCII fast paths).
[[nodiscard]] int combiningClass(char32_t cp) noexcept;
[[nodiscard]] char32_t toLowerCodePoint(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeLower(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeUpper(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeLetter(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeDigit(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeLetterOrNumber(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeMark(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeNonSpacingMark(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeSpacingCombiningMark(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeControlOrFormat(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodePrintable(char32_t cp) noexcept;
[[nodiscard]] bool isUnicodeSpace(char32_t cp) noexcept;

// Unicode NFC / NFD / NFKD normalization via libutf8proc.
[[nodiscard]] std::string normalizeNfc(std::string_view text);
[[nodiscard]] std::string normalizeNfd(std::string_view text);
[[nodiscard]] std::string normalizeNfkd(std::string_view text);

// Unicode case folding with NFC composition via libutf8proc.
[[nodiscard]] std::string caseFold(std::string_view text);

// Unicode lowercase conversion (ASCII fast path, libutf8proc otherwise).
[[nodiscard]] std::string toLowerUnicode(std::string_view text);

// ASCII-only lowercase / uppercase conversions (non-ASCII bytes preserved).
[[nodiscard]] std::string toLowerAscii(std::string_view text);
[[nodiscard]] std::string toUpperAscii(std::string_view text);
[[nodiscard]] bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept;

// Trims leading and trailing ASCII whitespace.
[[nodiscard]] std::string_view trim(std::string_view text) noexcept;

// Trims leading and trailing Unicode whitespace.
[[nodiscard]] std::string trimUnicode(std::string_view text);

// Trims leading/trailing Unicode whitespace and collapses internal runs of
// Unicode whitespace to a single ASCII space.
[[nodiscard]] std::string simplified(std::string_view text);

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

// The folded form containsCaseInsensitive compares: for a non-empty needle, it
// returns true exactly when foldForContains(haystack) contains
// foldForContains(needle). Lets a caller fold stored text once.
[[nodiscard]] std::string foldForContains(std::string_view text);

// Returns true when POSIX newlocale(LC_COLLATE_MASK, localeName, 0) succeeds.
[[nodiscard]] bool isCollationLocaleAvailable(const char *localeName) noexcept;

// Thread-safe locale-aware UTF-8 collation using POSIX strcoll_l against the
// process environment locale (LC_ALL / LC_COLLATE / LANG), falling back to
// C.UTF-8 and then case-folded comparison if unavailable. Returns -1, 0, or 1.
[[nodiscard]] int compareCollate(std::string_view a, std::string_view b);

// Explicit-locale overload of compareCollate. Passing nullptr or "" uses the
// environment locale. Falls back cleanly if localeName is unavailable.
[[nodiscard]] int compareCollate(std::string_view a, std::string_view b, const char *localeName);

// Case-insensitive natural UTF-8 comparison where embedded ASCII digit runs
// compare numerically (for example, "Track 2" sorts before "Track 11") and
// non-digit segments use locale-aware collation.
[[nodiscard]] int compareNaturalCaseInsensitive(std::string_view a, std::string_view b);

// The two halves of compareNaturalCaseInsensitive. A sort that compares each
// text many times prepares its key once.
[[nodiscard]] std::string naturalSortKey(std::string_view text);
[[nodiscard]] int compareNaturalSortKeys(std::string_view a, std::string_view b);

// Explicit-locale overload of compareNaturalCaseInsensitive.
[[nodiscard]] int compareNaturalCaseInsensitive(
    std::string_view a,
    std::string_view b,
    const char *localeName);

} // namespace muzaiten::native
