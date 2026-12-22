#include "native/Utf8.h"

#include <utf8proc.h>

#include <cstdint>
#include <cstdlib>

namespace muzaiten::native {

namespace {

bool isAsciiSpace(char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

char lowerAsciiChar(char ch) noexcept
{
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

bool isPureAscii(std::string_view text) noexcept
{
    for (const char ch : text) {
        if ((static_cast<unsigned char>(ch) & 0x80u) != 0) {
            return false;
        }
    }
    return true;
}

std::string mapUtf8(std::string_view text, utf8proc_option_t options)
{
    if (text.empty()) {
        return {};
    }
    utf8proc_uint8_t *mapped = nullptr;
    const utf8proc_ssize_t len = ::utf8proc_map(
        reinterpret_cast<const utf8proc_uint8_t *>(text.data()),
        static_cast<utf8proc_ssize_t>(text.size()),
        &mapped,
        options);
    if (len < 0 || mapped == nullptr) {
        std::free(mapped);
        return std::string(text);
    }
    std::string result(reinterpret_cast<const char *>(mapped), static_cast<size_t>(len));
    std::free(mapped);
    return result;
}

} // namespace

bool isValidUtf8(std::string_view text) noexcept
{
    const auto *bytes = reinterpret_cast<const uint8_t *>(text.data());
    const size_t n = text.size();
    size_t i = 0;

    while (i < n) {
        const uint8_t b0 = bytes[i];
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= n) {
                return false;
            }
            const uint8_t b1 = bytes[i + 1];
            if ((b1 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= n) {
                return false;
            }
            const uint8_t b1 = bytes[i + 1];
            const uint8_t b2 = bytes[i + 2];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            // Reject overlong 3-byte sequences and UTF-16 surrogates (U+D800..U+DFFF).
            if (b0 == 0xE0u && b1 < 0xA0u) {
                return false;
            }
            if (b0 == 0xEDu && b1 >= 0xA0u) {
                return false;
            }
            i += 3;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= n) {
                return false;
            }
            const uint8_t b1 = bytes[i + 1];
            const uint8_t b2 = bytes[i + 2];
            const uint8_t b3 = bytes[i + 3];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            // Reject overlong 4-byte sequences and code points > U+10FFFF.
            if (b0 == 0xF0u && b1 < 0x90u) {
                return false;
            }
            if (b0 == 0xF4u && b1 > 0x8Fu) {
                return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

std::string normalizeNfc(std::string_view text)
{
    return mapUtf8(text, static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPOSE));
}

std::string caseFold(std::string_view text)
{
    return mapUtf8(
        text,
        static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPOSE | UTF8PROC_CASEFOLD));
}

std::string toLowerAscii(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(lowerAsciiChar(ch));
    }
    return out;
}

std::string_view trim(std::string_view text) noexcept
{
    size_t start = 0;
    size_t end = text.size();
    while (start < end && isAsciiSpace(text[start])) {
        ++start;
    }
    while (end > start && isAsciiSpace(text[end - 1])) {
        --end;
    }
    return text.substr(start, end - start);
}

std::vector<std::string_view> split(std::string_view text, char delimiter, bool keepEmpty)
{
    std::vector<std::string_view> parts;
    size_t pos = 0;
    for (;;) {
        const size_t next = text.find(delimiter, pos);
        const std::string_view token = (next == std::string_view::npos)
            ? text.substr(pos)
            : text.substr(pos, next - pos);
        if (keepEmpty || !token.empty()) {
            parts.push_back(token);
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return parts;
}

std::vector<std::string_view> split(
    std::string_view text,
    std::string_view delimiter,
    bool keepEmpty)
{
    std::vector<std::string_view> parts;
    if (delimiter.empty()) {
        if (keepEmpty || !text.empty()) {
            parts.push_back(text);
        }
        return parts;
    }
    size_t pos = 0;
    for (;;) {
        const size_t next = text.find(delimiter, pos);
        const std::string_view token = (next == std::string_view::npos)
            ? text.substr(pos)
            : text.substr(pos, next - pos);
        if (keepEmpty || !token.empty()) {
            parts.push_back(token);
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + delimiter.size();
    }
    return parts;
}

bool startsWith(std::string_view text, std::string_view prefix) noexcept
{
    return text.starts_with(prefix);
}

bool endsWith(std::string_view text, std::string_view suffix) noexcept
{
    return text.ends_with(suffix);
}

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle)
{
    if (needle.empty()) {
        return true;
    }
    if (isPureAscii(haystack) && isPureAscii(needle)) {
        if (needle.size() > haystack.size()) {
            return false;
        }
        const size_t limit = haystack.size() - needle.size();
        for (size_t i = 0; i <= limit; ++i) {
            bool match = true;
            for (size_t j = 0; j < needle.size(); ++j) {
                if (lowerAsciiChar(haystack[i + j]) != lowerAsciiChar(needle[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return true;
            }
        }
        return false;
    }

    const std::string foldedHaystack = caseFold(haystack);
    const std::string foldedNeedle = caseFold(needle);
    return foldedHaystack.find(foldedNeedle) != std::string::npos;
}

} // namespace muzaiten::native
