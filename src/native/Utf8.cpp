#include "native/Utf8.h"

#include <utf8proc.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <locale.h>
#include <utility>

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

char upperAsciiChar(char ch) noexcept
{
    if (ch >= 'a' && ch <= 'z') {
        return static_cast<char>(ch - 'a' + 'A');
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

std::string normalizeNfd(std::string_view text)
{
    return mapUtf8(text, static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_DECOMPOSE));
}

std::string normalizeNfkd(std::string_view text)
{
    return mapUtf8(
        text,
        static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_DECOMPOSE | UTF8PROC_COMPAT));
}

std::string caseFold(std::string_view text)
{
    return mapUtf8(
        text,
        static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_CASEFOLD));
}

size_t decodeUtf8(std::string_view text, size_t offset, char32_t &cp) noexcept
{
    if (offset >= text.size()) {
        cp = 0;
        return 0;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(text.data());
    const size_t n = text.size();
    const uint8_t b0 = bytes[offset];
    if (b0 <= 0x7Fu) {
        cp = b0;
        return 1;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu && offset + 1 < n) {
        const uint8_t b1 = bytes[offset + 1];
        if ((b1 & 0xC0u) == 0x80u) {
            cp = ((static_cast<char32_t>(b0 & 0x1Fu)) << 6) | static_cast<char32_t>(b1 & 0x3Fu);
            return 2;
        }
    } else if (b0 >= 0xE0u && b0 <= 0xEFu && offset + 2 < n) {
        const uint8_t b1 = bytes[offset + 1];
        const uint8_t b2 = bytes[offset + 2];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u
            && !(b0 == 0xE0u && b1 < 0xA0u)
            && !(b0 == 0xEDu && b1 >= 0xA0u)) {
            cp = ((static_cast<char32_t>(b0 & 0x0Fu)) << 12)
                | ((static_cast<char32_t>(b1 & 0x3Fu)) << 6)
                | static_cast<char32_t>(b2 & 0x3Fu);
            return 3;
        }
    } else if (b0 >= 0xF0u && b0 <= 0xF4u && offset + 3 < n) {
        const uint8_t b1 = bytes[offset + 1];
        const uint8_t b2 = bytes[offset + 2];
        const uint8_t b3 = bytes[offset + 3];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u
            && !(b0 == 0xF0u && b1 < 0x90u)
            && !(b0 == 0xF4u && b1 > 0x8Fu)) {
            cp = ((static_cast<char32_t>(b0 & 0x07u)) << 18)
                | ((static_cast<char32_t>(b1 & 0x3Fu)) << 12)
                | ((static_cast<char32_t>(b2 & 0x3Fu)) << 6)
                | static_cast<char32_t>(b3 & 0x3Fu);
            return 4;
        }
    }
    cp = 0xFFFDu;
    return 1;
}

void appendUtf8(std::string &out, char32_t cp)
{
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        cp = 0xFFFDu;
    }
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

size_t countUtf8CodePoints(std::string_view text) noexcept
{
    size_t count = 0;
    size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        offset += decodeUtf8(text, offset, cp);
        ++count;
    }
    return count;
}

std::u16string utf8ToUtf16Lossy(std::string_view text)
{
    std::u16string out;
    out.reserve(text.size());
    size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        offset += decodeUtf8(text, offset, cp);
        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            const char32_t adjusted = cp - 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (adjusted >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (adjusted & 0x3FFu)));
        }
    }
    return out;
}

std::string utf16ToUtf8(std::u16string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char16_t c = text[i];
        if (c >= 0xD800u && c <= 0xDBFFu && i + 1 < text.size()) {
            const char16_t lo = text[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                const char32_t cp = 0x10000u
                    + ((static_cast<char32_t>(c - 0xD800u)) << 10)
                    + static_cast<char32_t>(lo - 0xDC00u);
                appendUtf8(out, cp);
                ++i;
                continue;
            }
        }
        if (c >= 0xD800u && c <= 0xDFFFu) {
            appendUtf8(out, 0xFFFDu);
        } else {
            appendUtf8(out, static_cast<char32_t>(c));
        }
    }
    return out;
}

int combiningClass(char32_t cp) noexcept
{
    if (cp < 0x0300u || cp > 0x10FFFFu) {
        return 0;
    }
    const utf8proc_property_t *prop = ::utf8proc_get_property(static_cast<utf8proc_int32_t>(cp));
    return prop ? static_cast<int>(prop->combining_class) : 0;
}

char32_t toLowerCodePoint(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return (cp >= U'A' && cp <= U'Z') ? (cp + 0x20u) : cp;
    }
    if (cp > 0x10FFFFu) {
        return cp;
    }
    return static_cast<char32_t>(::utf8proc_tolower(static_cast<utf8proc_int32_t>(cp)));
}

bool isUnicodeLower(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return cp >= U'a' && cp <= U'z';
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    return ::utf8proc_category(static_cast<utf8proc_int32_t>(cp)) == UTF8PROC_CATEGORY_LL;
}

bool isUnicodeUpper(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return cp >= U'A' && cp <= U'Z';
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    return ::utf8proc_category(static_cast<utf8proc_int32_t>(cp)) == UTF8PROC_CATEGORY_LU;
}

bool isUnicodeLetter(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z');
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    const auto cat = ::utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat == UTF8PROC_CATEGORY_LU || cat == UTF8PROC_CATEGORY_LL
        || cat == UTF8PROC_CATEGORY_LT || cat == UTF8PROC_CATEGORY_LM
        || cat == UTF8PROC_CATEGORY_LO;
}

bool isUnicodeDigit(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return cp >= U'0' && cp <= U'9';
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    return ::utf8proc_category(static_cast<utf8proc_int32_t>(cp)) == UTF8PROC_CATEGORY_ND;
}

bool isUnicodeLetterOrNumber(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z') || (cp >= U'0' && cp <= U'9');
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    const auto cat = ::utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat == UTF8PROC_CATEGORY_LU || cat == UTF8PROC_CATEGORY_LL
        || cat == UTF8PROC_CATEGORY_LT || cat == UTF8PROC_CATEGORY_LM
        || cat == UTF8PROC_CATEGORY_LO || cat == UTF8PROC_CATEGORY_ND
        || cat == UTF8PROC_CATEGORY_NL || cat == UTF8PROC_CATEGORY_NO;
}

bool isUnicodeMark(char32_t cp) noexcept
{
    if (cp <= 0x7Fu || cp > 0x10FFFFu) {
        return false;
    }
    const auto cat = ::utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat == UTF8PROC_CATEGORY_MN || cat == UTF8PROC_CATEGORY_MC || cat == UTF8PROC_CATEGORY_ME;
}

bool isUnicodeNonSpacingMark(char32_t cp) noexcept
{
    if (cp <= 0x7Fu || cp > 0x10FFFFu) {
        return false;
    }
    return ::utf8proc_category(static_cast<utf8proc_int32_t>(cp)) == UTF8PROC_CATEGORY_MN;
}

bool isUnicodeSpacingCombiningMark(char32_t cp) noexcept
{
    if (cp <= 0x7Fu || cp > 0x10FFFFu) {
        return false;
    }
    return ::utf8proc_category(static_cast<utf8proc_int32_t>(cp)) == UTF8PROC_CATEGORY_MC;
}

bool isUnicodeControlOrFormat(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return cp < 0x20u || cp == 0x7Fu;
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    const auto cat = ::utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat == UTF8PROC_CATEGORY_CC || cat == UTF8PROC_CATEGORY_CF;
}

bool isUnicodePrintable(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return cp >= 0x20u && cp <= 0x7Eu;
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    const auto cat = ::utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat != UTF8PROC_CATEGORY_CC
        && cat != UTF8PROC_CATEGORY_CF
        && cat != UTF8PROC_CATEGORY_CS
        && cat != UTF8PROC_CATEGORY_CO
        && cat != UTF8PROC_CATEGORY_CN
        && cat != UTF8PROC_CATEGORY_ZL
        && cat != UTF8PROC_CATEGORY_ZP;
}

bool isUnicodeSpace(char32_t cp) noexcept
{
    if (cp <= 0x7Fu) {
        return isAsciiSpace(static_cast<char>(cp));
    }
    if (cp == 0x0085u || cp == 0x00A0u) {
        return true;
    }
    if (cp > 0x10FFFFu) {
        return false;
    }
    const auto cat = ::utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat == UTF8PROC_CATEGORY_ZS || cat == UTF8PROC_CATEGORY_ZL || cat == UTF8PROC_CATEGORY_ZP;
}

std::string toLowerUnicode(std::string_view text)
{
    if (isPureAscii(text)) {
        return toLowerAscii(text);
    }
    std::string out;
    out.reserve(text.size());
    size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        offset += decodeUtf8(text, offset, cp);
        appendUtf8(out, toLowerCodePoint(cp));
    }
    return out;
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

std::string toUpperAscii(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(upperAsciiChar(ch));
    }
    return out;
}

bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (lowerAsciiChar(a[i]) != lowerAsciiChar(b[i])) {
            return false;
        }
    }
    return true;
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

std::string trimUnicode(std::string_view text)
{
    if (isPureAscii(text)) {
        return std::string(trim(text));
    }
    size_t start = 0;
    char32_t cp = 0;
    while (start < text.size()) {
        const size_t step = decodeUtf8(text, start, cp);
        if (!isUnicodeSpace(cp)) {
            break;
        }
        start += step;
    }
    size_t end = start;
    size_t pos = start;
    while (pos < text.size()) {
        const size_t step = decodeUtf8(text, pos, cp);
        pos += step;
        if (!isUnicodeSpace(cp)) {
            end = pos;
        }
    }
    return std::string(text.substr(start, end - start));
}

std::string simplified(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    bool pendingSpace = false;
    size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        const size_t step = decodeUtf8(text, offset, cp);
        if (isUnicodeSpace(cp)) {
            if (!out.empty()) {
                pendingSpace = true;
            }
        } else {
            if (pendingSpace) {
                out.push_back(' ');
                pendingSpace = false;
            }
            out.append(text.data() + offset, step);
        }
        offset += step;
    }
    return out;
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

    return foldForContains(haystack).find(foldForContains(needle)) != std::string::npos;
}

std::string foldForContains(std::string_view text)
{
    if (isPureAscii(text)) {
        return toLowerAscii(text);
    }
    return mapUtf8(
        text,
        static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPOSE | UTF8PROC_CASEFOLD));
}

namespace {

class CollationLocaleHandle {
public:
    CollationLocaleHandle() noexcept = default;
    explicit CollationLocaleHandle(const char *name) noexcept
        : handle_(name != nullptr ? ::newlocale(LC_COLLATE_MASK, name, static_cast<locale_t>(0)) : static_cast<locale_t>(0))
    {
    }
    ~CollationLocaleHandle() noexcept
    {
        if (handle_ != static_cast<locale_t>(0)) {
            ::freelocale(handle_);
        }
    }

    CollationLocaleHandle(const CollationLocaleHandle &) = delete;
    CollationLocaleHandle &operator=(const CollationLocaleHandle &) = delete;
    CollationLocaleHandle(CollationLocaleHandle &&other) noexcept
        : handle_(std::exchange(other.handle_, static_cast<locale_t>(0)))
    {
    }
    CollationLocaleHandle &operator=(CollationLocaleHandle &&other) noexcept
    {
        if (this != &other) {
            if (handle_ != static_cast<locale_t>(0)) {
                ::freelocale(handle_);
            }
            handle_ = std::exchange(other.handle_, static_cast<locale_t>(0));
        }
        return *this;
    }

    [[nodiscard]] locale_t get() const noexcept { return handle_; }

private:
    locale_t handle_ = static_cast<locale_t>(0);
};

locale_t defaultCollationLocale() noexcept
{
    static const CollationLocaleHandle cached = []() {
        if (CollationLocaleHandle env(""); env.get() != static_cast<locale_t>(0)) {
            return env;
        }
        if (CollationLocaleHandle cUtf8("C.UTF-8"); cUtf8.get() != static_cast<locale_t>(0)) {
            return cUtf8;
        }
        return CollationLocaleHandle("C.utf8");
    }();
    return cached.get();
}

locale_t resolveCollationLocale(const char *localeName)
{
    if (localeName == nullptr || localeName[0] == '\0') {
        return defaultCollationLocale();
    }
    struct ThreadCache {
        std::string name;
        CollationLocaleHandle handle;
        bool initialized = false;
    };
    thread_local ThreadCache cache;
    if (!cache.initialized || cache.name != localeName) {
        cache.name = localeName;
        cache.handle = CollationLocaleHandle(localeName);
        cache.initialized = true;
    }
    return cache.handle.get() != static_cast<locale_t>(0)
        ? cache.handle.get()
        : defaultCollationLocale();
}

int strcollSegment(std::string_view a, std::string_view b, locale_t loc)
{
    constexpr size_t kStackCap = 256;
    char stackA[kStackCap];
    char stackB[kStackCap];
    std::string heapA;
    std::string heapB;

    const char *ptrA = nullptr;
    if (a.size() < kStackCap) {
        if (!a.empty()) {
            std::memcpy(stackA, a.data(), a.size());
        }
        stackA[a.size()] = '\0';
        ptrA = stackA;
    } else {
        heapA.assign(a);
        ptrA = heapA.c_str();
    }

    const char *ptrB = nullptr;
    if (b.size() < kStackCap) {
        if (!b.empty()) {
            std::memcpy(stackB, b.data(), b.size());
        }
        stackB[b.size()] = '\0';
        ptrB = stackB;
    } else {
        heapB.assign(b);
        ptrB = heapB.c_str();
    }

    const int cmp = ::strcoll_l(ptrA, ptrB, loc);
    return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
}

int collateWithLocale(std::string_view a, std::string_view b, locale_t loc)
{
    if (a == b) {
        return 0;
    }
    if (loc != static_cast<locale_t>(0)) {
        const bool hasNulA = a.find('\0') != std::string_view::npos;
        const bool hasNulB = b.find('\0') != std::string_view::npos;
        if (!hasNulA && !hasNulB) {
            return strcollSegment(a, b, loc);
        }
        size_t posA = 0;
        size_t posB = 0;
        for (;;) {
            const size_t nulA = a.find('\0', posA);
            const size_t nulB = b.find('\0', posB);
            const std::string_view segA = nulA == std::string_view::npos
                ? a.substr(posA)
                : a.substr(posA, nulA - posA);
            const std::string_view segB = nulB == std::string_view::npos
                ? b.substr(posB)
                : b.substr(posB, nulB - posB);
            if (segA != segB) {
                const int cmp = strcollSegment(segA, segB, loc);
                if (cmp != 0) {
                    return cmp;
                }
            }
            const bool moreA = nulA != std::string_view::npos;
            const bool moreB = nulB != std::string_view::npos;
            if (!moreA && !moreB) {
                return 0;
            }
            if (!moreA) {
                return -1;
            }
            if (!moreB) {
                return 1;
            }
            posA = nulA + 1;
            posB = nulB + 1;
        }
    }

    const std::string fa = isPureAscii(a) ? toLowerAscii(a) : caseFold(a);
    const std::string fb = isPureAscii(b) ? toLowerAscii(b) : caseFold(b);
    if (fa != fb) {
        return fa < fb ? -1 : 1;
    }
    return a < b ? -1 : 1;
}

bool isAsciiDigit(char ch) noexcept
{
    return ch >= '0' && ch <= '9';
}

int compareNaturalFolded(std::string_view fa, std::string_view fb, locale_t loc)
{
    if (fa == fb) {
        return 0;
    }

    size_t ia = 0;
    size_t ib = 0;
    int zeroRunTiebreak = 0;

    for (;;) {
        const size_t textStartA = ia;
        while (ia < fa.size() && !isAsciiDigit(fa[ia])) {
            ++ia;
        }
        const size_t textStartB = ib;
        while (ib < fb.size() && !isAsciiDigit(fb[ib])) {
            ++ib;
        }
        const std::string_view segA(fa.data() + textStartA, ia - textStartA);
        const std::string_view segB(fb.data() + textStartB, ib - textStartB);
        if (segA != segB) {
            const int cmp = collateWithLocale(segA, segB, loc);
            if (cmp != 0) {
                return cmp;
            }
        }

        if (ia == fa.size() && ib == fb.size()) {
            return zeroRunTiebreak;
        }
        if (ia == fa.size()) {
            return -1;
        }
        if (ib == fb.size()) {
            return 1;
        }

        const size_t startA = ia;
        const size_t startB = ib;
        while (ia < fa.size() && fa[ia] == '0') {
            ++ia;
        }
        while (ib < fb.size() && fb[ib] == '0') {
            ++ib;
        }
        const size_t sigA = ia;
        const size_t sigB = ib;
        while (ia < fa.size() && isAsciiDigit(fa[ia])) {
            ++ia;
        }
        while (ib < fb.size() && isAsciiDigit(fb[ib])) {
            ++ib;
        }
        const size_t lenA = ia - sigA;
        const size_t lenB = ib - sigB;
        if (lenA != lenB) {
            return lenA < lenB ? -1 : 1;
        }
        for (size_t k = 0; k < lenA; ++k) {
            if (fa[sigA + k] != fb[sigB + k]) {
                return fa[sigA + k] < fb[sigB + k] ? -1 : 1;
            }
        }
        if (zeroRunTiebreak == 0) {
            const size_t totalA = ia - startA;
            const size_t totalB = ib - startB;
            if (totalA != totalB) {
                zeroRunTiebreak = totalA < totalB ? -1 : 1;
            }
        }
    }
}

int compareNaturalWithLocale(std::string_view a, std::string_view b, locale_t loc)
{
    if (a == b) {
        return 0;
    }
    return compareNaturalFolded(naturalSortKey(a), naturalSortKey(b), loc);
}

} // namespace

bool isCollationLocaleAvailable(const char *localeName) noexcept
{
    if (localeName == nullptr) {
        return false;
    }
    const CollationLocaleHandle probe(localeName);
    return probe.get() != static_cast<locale_t>(0);
}

int compareCollate(std::string_view a, std::string_view b)
{
    return collateWithLocale(a, b, defaultCollationLocale());
}

int compareCollate(std::string_view a, std::string_view b, const char *localeName)
{
    return collateWithLocale(a, b, resolveCollationLocale(localeName));
}

std::string naturalSortKey(std::string_view text)
{
    return isPureAscii(text) ? toLowerAscii(text) : caseFold(text);
}

int compareNaturalSortKeys(std::string_view a, std::string_view b)
{
    return compareNaturalFolded(a, b, defaultCollationLocale());
}

int compareNaturalCaseInsensitive(std::string_view a, std::string_view b)
{
    return compareNaturalWithLocale(a, b, defaultCollationLocale());
}

int compareNaturalCaseInsensitive(
    std::string_view a,
    std::string_view b,
    const char *localeName)
{
    return compareNaturalWithLocale(a, b, resolveCollationLocale(localeName));
}

std::optional<std::u16string> utf8ToUtf16Strict(std::string_view text)
{
    const auto *bytes = reinterpret_cast<const uint8_t *>(text.data());
    const size_t n = text.size();
    std::u16string out;
    out.reserve(n);
    size_t i = 0;

    while (i < n) {
        const uint8_t b0 = bytes[i];
        if (b0 <= 0x7Fu) {
            out.push_back(static_cast<char16_t>(b0));
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= n) return std::nullopt;
            const uint8_t b1 = bytes[i + 1];
            if ((b1 & 0xC0u) != 0x80u) return std::nullopt;
            const uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 2;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= n) return std::nullopt;
            const uint8_t b1 = bytes[i + 1];
            const uint8_t b2 = bytes[i + 2];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return std::nullopt;
            if (b0 == 0xE0u && b1 < 0xA0u) return std::nullopt;
            if (b0 == 0xEDu && b1 >= 0xA0u) return std::nullopt;
            const uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 3;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= n) return std::nullopt;
            const uint8_t b1 = bytes[i + 1];
            const uint8_t b2 = bytes[i + 2];
            const uint8_t b3 = bytes[i + 3];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return std::nullopt;
            }
            if (b0 == 0xF0u && b1 < 0x90u) return std::nullopt;
            if (b0 == 0xF4u && b1 > 0x8Fu) return std::nullopt;
            const uint32_t cp = ((b0 & 0x07u) << 18)
                | ((b1 & 0x3Fu) << 12)
                | ((b2 & 0x3Fu) << 6)
                | (b3 & 0x3Fu);
            const uint32_t adjusted = cp - 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (adjusted >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (adjusted & 0x3FFu)));
            i += 4;
            continue;
        }
        return std::nullopt;
    }

    return out;
}

} // namespace muzaiten::native
