#include "scanner/PathMetadataGuesser.h"

#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Heuristics adapted from Web Scrobbler / Metadata Filter (MIT). See the header.
namespace {

// First-separator split (Web Scrobbler `defaultSeparators` + `splitString`).
// Ordered so multi-char separators win over their single-char prefixes.
constexpr std::array<std::string_view, 10> kSeparators = {
    " \xE2\x80\x93 ", // spaced en dash (U+2013)
    " \xE2\x80\x94 ", // spaced em dash (U+2014)
    " - ",
    " ~ ",
    " // ",
    " | ",
    " \xC2\xB7 ",     // spaced middle dot (U+00B7)
    "\xE2\x80\x93",   // en dash (U+2013)
    "\xE2\x80\x94",   // em dash (U+2014)
    " / ",
};

// {left, right} split on the first separator found, or {whole, ""} if none.
std::pair<std::string, std::string> splitOnFirstSeparator(std::string_view text)
{
    std::size_t bestIndex = std::string_view::npos;
    std::size_t bestLength = 0;
    for (const std::string_view sep : kSeparators) {
        const std::size_t index = text.find(sep);
        if (index != std::string_view::npos && (bestIndex == std::string_view::npos || index < bestIndex)) {
            bestIndex = index;
            bestLength = sep.size();
        }
    }
    if (bestIndex == std::string_view::npos) {
        return {std::string(text), {}};
    }
    return {std::string(text.substr(0, bestIndex)), std::string(text.substr(bestIndex + bestLength))};
}

bool isAsciiDigit(char32_t c) noexcept
{
    return c >= U'0' && c <= U'9';
}

bool isWordChar(char32_t c) noexcept
{
    return muzaiten::native::isUnicodeLetterOrNumber(c) || c == U'_';
}

bool isYear4(const std::u32string &s, std::size_t pos) noexcept
{
    return pos + 4 <= s.size()
        && ((s[pos] == U'1' && s[pos + 1] == U'9')
            || (s[pos] == U'2' && s[pos + 1] == U'0'))
        && isAsciiDigit(s[pos + 2]) && isAsciiDigit(s[pos + 3]);
}

std::u32string toCodePoints(std::string_view text)
{
    std::u32string out;
    out.reserve(text.size());
    std::size_t offset = 0;
    char32_t cp = 0;
    while (const std::size_t step = muzaiten::native::decodeUtf8(text, offset, cp)) {
        out.push_back(cp);
        offset += step;
    }
    return out;
}

std::string fromCodePoints(std::u32string_view cps)
{
    std::string out;
    out.reserve(cps.size());
    for (const char32_t cp : cps) {
        muzaiten::native::appendUtf8(out, cp);
    }
    return out;
}

bool startsWithU32(std::u32string_view haystack, std::size_t pos, std::string_view asciiNeedle) noexcept
{
    if (pos + asciiNeedle.size() > haystack.size()) return false;
    for (std::size_t i = 0; i < asciiNeedle.size(); ++i) {
        if (haystack[pos + i] != static_cast<char32_t>(static_cast<unsigned char>(asciiNeedle[i]))) {
            return false;
        }
    }
    return true;
}

bool isTechnicalBracketContent(std::u32string_view content)
{
    static constexpr std::array<std::string_view, 14> kTokens = {
        "flac",    "mp3",
        "mqa",     "dsd",
        "sacd",    "cd",
        "dvd",     "blu-ray",
        "bit",     "khz",
        "hz",      "eac",
        "vinyl",   "lp",
    };
    const std::u32string lower = toCodePoints(muzaiten::native::toLowerUnicode(fromCodePoints(content)));
    const std::size_t n = lower.size();

    // Check word-bounded technical tokens.
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0 && isWordChar(lower[i - 1])) {
            continue;
        }
        for (const std::string_view tok : kTokens) {
            if (startsWithU32(lower, i, tok)) {
                const std::size_t end = i + tok.size();
                if (end == n || !isWordChar(lower[end])) {
                    return true;
                }
            }
        }
    }

    // Check \d+\s*(?:bit|kHz|Hz)
    for (std::size_t i = 0; i < n; ++i) {
        if (!isAsciiDigit(lower[i])) {
            continue;
        }
        std::size_t j = i;
        while (j < n && isAsciiDigit(lower[j])) {
            ++j;
        }
        while (j < n && muzaiten::native::isUnicodeSpace(lower[j])) {
            ++j;
        }
        if (startsWithU32(lower, j, "bit")
            || startsWithU32(lower, j, "khz")
            || startsWithU32(lower, j, "hz")) {
            return true;
        }
    }
    return false;
}

void removeEmptyBrackets(std::u32string &text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const char32_t open = text[i];
        if (open == U'(' || open == U'[') {
            const char32_t expectedClose = (open == U'(') ? U')' : U']';
            std::size_t j = i + 1;
            while (j < text.size() && muzaiten::native::isUnicodeSpace(text[j])) {
                ++j;
            }
            if (j < text.size() && text[j] == expectedClose) {
                text.erase(i, j - i + 1);
                continue;
            }
        }
        ++i;
    }
}

void removeLeadingYearBracket(std::u32string &text)
{
    const std::size_t n = text.size();
    std::size_t pos = 0;
    while (pos < n && muzaiten::native::isUnicodeSpace(text[pos])) {
        ++pos;
    }
    if (pos >= n || (text[pos] != U'[' && text[pos] != U'(')) {
        return;
    }
    ++pos;
    while (pos < n && muzaiten::native::isUnicodeSpace(text[pos])) {
        ++pos;
    }
    if (!isYear4(text, pos)) {
        return;
    }
    pos += 4;
    while (pos < n && muzaiten::native::isUnicodeSpace(text[pos])) {
        ++pos;
    }
    if (pos >= n || (text[pos] != U']' && text[pos] != U')')) {
        return;
    }
    ++pos;
    while (pos < n && muzaiten::native::isUnicodeSpace(text[pos])) {
        ++pos;
    }
    text.erase(0, pos);
}

void removeTechnicalBrackets(std::u32string &text)
{
    std::size_t offset = 0;
    while (offset < text.size()) {
        std::size_t open = std::u32string::npos;
        for (std::size_t i = offset; i < text.size(); ++i) {
            const char32_t c = text[i];
            if (c == U'[' || c == U'(') {
                open = i;
                break;
            }
        }
        if (open == std::u32string::npos) {
            break;
        }
        std::size_t close = std::u32string::npos;
        for (std::size_t i = open + 1; i < text.size(); ++i) {
            const char32_t c = text[i];
            if (c == U']' || c == U')') {
                close = i;
                break;
            }
        }
        if (close == std::u32string::npos) {
            break;
        }
        if (isTechnicalBracketContent(std::u32string_view(text).substr(open + 1, close - open - 1))) {
            std::size_t start = open;
            while (start > 0 && muzaiten::native::isUnicodeSpace(text[start - 1])) {
                --start;
            }
            text.erase(start, close - start + 1);
            offset = start;
        } else {
            offset = close + 1;
        }
    }
}

void collapseWhitespace(std::u32string &text)
{
    std::u32string out;
    out.reserve(text.size());
    bool inSpace = false;
    for (const char32_t c : text) {
        if (muzaiten::native::isUnicodeSpace(c)) {
            if (!inSpace) {
                out.push_back(U' ');
                inSpace = true;
            }
        } else {
            out.push_back(c);
            inSpace = false;
        }
    }
    text = std::move(out);
}

// Tidy a guessed field: underscores -> spaces, drop empty brackets, collapse runs
// of whitespace, and trim leading/trailing junk symbols (Metadata Filter's
// TRIM_SYMBOLS rules).
std::string clean(std::string_view input)
{
    std::u32string text = toCodePoints(input);
    for (char32_t &c : text) {
        if (c == U'_') c = U' ';
    }
    removeEmptyBrackets(text);
    removeLeadingYearBracket(text);
    removeTechnicalBrackets(text);
    collapseWhitespace(text);

    const auto isJunk = [](char32_t c, bool allowAt) {
        return muzaiten::native::isUnicodeSpace(c) || c == U'/' || c == U','
            || c == U':' || c == U';' || c == U'~'
            || c == U'"' || c == U'-'
            || (allowAt && c == U'@');
    };
    std::size_t start = 0;
    while (start < text.size() && isJunk(text[start], true)) {
        ++start;
    }
    std::size_t end = text.size();
    while (end > start && isJunk(text[end - 1], false)) {
        --end;
    }
    return muzaiten::native::trimUnicode(fromCodePoints(std::u32string_view(text).substr(start, end - start)));
}

int parsePositiveAsciiDigits(std::u32string_view digits)
{
    int value = 0;
    for (const char32_t c : digits) {
        value = value * 10 + static_cast<int>(c - U'0');
    }
    return value;
}

// Strip a leading track number ("01 - ", "01.", "1)", "07 ") and return it.
// Only a 1-2 digit run followed by a plain space is taken, so a title like
// "100 Years" is not mistaken for a track number; any digit run followed by an
// explicit separator (-._)]) is taken.
int takeLeadingTrackNumber(std::string &textUtf8)
{
    const std::u32string text = toCodePoints(textUtf8);
    const std::size_t n = text.size();
    std::size_t pos = 0;
    while (pos < n && muzaiten::native::isUnicodeSpace(text[pos])) {
        ++pos;
    }
    const std::size_t digitStart = pos;
    while (pos < n && isAsciiDigit(text[pos])) {
        ++pos;
    }
    const std::size_t digitLen = pos - digitStart;
    if (digitLen == 0) {
        return 0;
    }

    // Try withSeparator: ^\s*(\d{1,3})\s*[-._)\]]+\s*
    if (digitLen <= 3) {
        std::size_t p = pos;
        while (p < n && muzaiten::native::isUnicodeSpace(text[p])) {
            ++p;
        }
        const auto isSep = [](char32_t c) {
            return c == U'-' || c == U'.'
                || c == U'_' || c == U')' || c == U']';
        };
        const std::size_t sepStart = p;
        while (p < n && isSep(text[p])) {
            ++p;
        }
        if (p > sepStart) {
            while (p < n && muzaiten::native::isUnicodeSpace(text[p])) {
                ++p;
            }
            const int number = parsePositiveAsciiDigits(std::u32string_view(text).substr(digitStart, digitLen));
            textUtf8 = fromCodePoints(std::u32string_view(text).substr(p));
            return number;
        }
    }

    // Try withSpace: ^\s*(\d{1,2})\s+(?=\D)
    if (digitLen <= 2) {
        std::size_t p = pos;
        while (p < n && muzaiten::native::isUnicodeSpace(text[p])) {
            ++p;
        }
        if (p > pos && p < n && !isAsciiDigit(text[p])) {
            const int number = parsePositiveAsciiDigits(std::u32string_view(text).substr(digitStart, digitLen));
            textUtf8 = fromCodePoints(std::u32string_view(text).substr(p));
            return number;
        }
    }

    return 0;
}

std::string withoutTrailingYear(std::string_view input)
{
    std::u32string text = toCodePoints(input);
    std::size_t end = text.size();
    while (end > 0 && muzaiten::native::isUnicodeSpace(text[end - 1])) {
        --end;
    }
    if (end > 0 && (text[end - 1] == U')' || text[end - 1] == U']')) {
        --end;
    }
    if (end >= 5 && isYear4(text, end - 4)) {
        std::size_t pos = end - 4;
        if (pos > 0 && (text[pos - 1] == U'(' || text[pos - 1] == U'[')) {
            --pos;
        }
        const std::size_t wsEnd = pos;
        while (pos > 0 && muzaiten::native::isUnicodeSpace(text[pos - 1])) {
            --pos;
        }
        if (pos < wsEnd) {
            text.resize(pos);
        }
    }
    return clean(fromCodePoints(text));
}

std::string relativePathUnderRoot(std::string_view libraryRoot, std::string_view filePath)
{
    if (libraryRoot.empty()) {
        return std::string(filePath);
    }
    const std::filesystem::path rootFs = std::filesystem::path(libraryRoot).lexically_normal();
    const std::filesystem::path fileFs = std::filesystem::path(filePath).lexically_normal();
    if (rootFs.is_absolute() != fileFs.is_absolute()) {
        return std::string(filePath);
    }
    const std::string rel = fileFs.lexically_relative(rootFs).string();
    if (rel.empty() || rel == "." || rel == ".." || rel.starts_with("../")) {
        return std::string(filePath);
    }
    return rel;
}

bool isLikelyUtilityDirectory(std::string_view name)
{
    const std::string normalized = muzaiten::native::toLowerUnicode(clean(name));
    if (normalized.empty()) {
        return true;
    }
    static constexpr std::array<std::string_view, 10> utilityNames = {
        "covers",
        "cover",
        "artwork",
        "art",
        "booklet",
        "booklets",
        "scans",
        "scan",
        "images",
        "image",
    };
    for (const std::string_view utility : utilityNames) {
        if (normalized == utility
            || (normalized.size() > utility.size()
                && normalized.starts_with(utility)
                && normalized[utility.size()] == ' ')) {
            return true;
        }
    }
    return false;
}

} // namespace

namespace PathMetadataGuesser {

GuessedMetadata guess(std::string_view filePath, std::string_view libraryRoot)
{
    GuessedMetadata guessed;

    // Directory components between the library root and the file decide how many
    // levels are Artist/Album. Fall back to the file's own parent dirs when the
    // path is not under the root (e.g. resolved through a link root).
    const std::string relative = relativePathUnderRoot(libraryRoot, filePath);
    std::vector<std::string_view> parts = muzaiten::native::split(relative, '/', /*keepEmpty=*/false);
    if (parts.empty()) {
        return guessed;
    }
    const std::string_view fileName = parts.back();
    parts.pop_back();  // parts now holds only directories
    const std::vector<std::string_view> &dirs = parts;

    if (dirs.size() >= 2) {
        const std::string_view rawArtist = dirs[dirs.size() - 2];
        const std::string_view rawAlbum = dirs[dirs.size() - 1];
        if (!isLikelyUtilityDirectory(rawAlbum)) {
            guessed.artist = clean(rawArtist);
            guessed.album = clean(rawAlbum);

            const auto albumSplit = splitOnFirstSeparator(rawAlbum);
            if (!albumSplit.second.empty()) {
                const std::string splitArtist = withoutTrailingYear(albumSplit.first);
                const std::string splitAlbum = clean(albumSplit.second);
                if (!splitAlbum.empty()
                    && (guessed.artist.empty()
                        || muzaiten::native::caseFold(splitArtist) == muzaiten::native::caseFold(guessed.artist)
                        || rawArtist.starts_with('@')
                        || muzaiten::native::containsCaseInsensitive(guessed.artist, "collection"))) {
                    guessed.artist = splitArtist.empty() ? guessed.artist : splitArtist;
                    guessed.album = splitAlbum;
                }
            }
        }
    } else if (dirs.size() == 1) {
        // A single containing folder is most useful as the artist (the artist
        // panel groups first); the album fills in from the real tags later.
        if (!isLikelyUtilityDirectory(dirs[0])) {
            guessed.artist = clean(dirs[0]);
        }
    }

    const std::size_t dot = fileName.rfind('.');
    std::string base(dot != std::string_view::npos ? fileName.substr(0, dot) : fileName);
    guessed.trackNumber = takeLeadingTrackNumber(base);

    if (guessed.artist.empty()) {
        // Flat layout: try to read "Artist - Title" out of the filename itself.
        const auto split = splitOnFirstSeparator(base);
        if (!split.second.empty()) {
            guessed.artist = clean(split.first);
            guessed.title = clean(split.second);
        } else {
            guessed.title = clean(base);
        }
    } else {
        // Directory already named the artist; keep the whole filename as the title
        // rather than risk mis-splitting a title that contains a dash.
        guessed.title = clean(base);
    }

    guessed.albumArtist = guessed.artist;
    return guessed;
}

} // namespace PathMetadataGuesser
