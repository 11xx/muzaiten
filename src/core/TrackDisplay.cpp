#include "core/TrackDisplay.h"

#include "core/Track.h"
#include "native/Utf8.h"

#include <chrono>
#include <cstdio>

namespace trackdisplay {

namespace {

bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool isAllAsciiDigits(std::string_view s) noexcept
{
    if (s.empty()) return false;
    for (const char c : s) {
        if (!isAsciiDigit(c)) return false;
    }
    return true;
}

bool isValidCalendarDate(int year, int month, int day) noexcept
{
    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return false;
    }
    const std::chrono::year_month_day ymd{
        std::chrono::year{year},
        std::chrono::month{static_cast<unsigned>(month)},
        std::chrono::day{static_cast<unsigned>(day)},
    };
    return ymd.ok();
}

std::string completeBaseNameOf(std::string_view filePath)
{
    const std::size_t slash = filePath.rfind('/');
    const std::string_view name = slash != std::string_view::npos ? filePath.substr(slash + 1) : filePath;
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos) {
        return std::string(name);
    }
    return std::string(name.substr(0, dot));
}

bool isDateSeparator(char c) noexcept
{
    return c == '-' || c == '/' || c == '.';
}

bool parseIsoDatePrefix(std::string_view trimmed, int &yearOut, int &monthOut, int &dayOut) noexcept
{
    if (trimmed.size() < 4 || !isAllAsciiDigits(trimmed.substr(0, 4))) {
        return false;
    }
    int y = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        y = y * 10 + (trimmed[i] - '0');
    }
    std::size_t pos = 4;
    int mo = 0;
    int d = 0;

    if (pos < trimmed.size() && isDateSeparator(trimmed[pos])) {
        const std::size_t moStart = pos + 1;
        std::size_t moEnd = moStart;
        while (moEnd < trimmed.size() && moEnd - moStart < 2 && isAsciiDigit(trimmed[moEnd])) {
            ++moEnd;
        }
        if (moEnd > moStart) {
            for (std::size_t i = moStart; i < moEnd; ++i) {
                mo = mo * 10 + (trimmed[i] - '0');
            }
            pos = moEnd;
            if (pos < trimmed.size() && isDateSeparator(trimmed[pos])) {
                const std::size_t dStart = pos + 1;
                std::size_t dEnd = dStart;
                while (dEnd < trimmed.size() && dEnd - dStart < 2 && isAsciiDigit(trimmed[dEnd])) {
                    ++dEnd;
                }
                if (dEnd > dStart) {
                    for (std::size_t i = dStart; i < dEnd; ++i) {
                        d = d * 10 + (trimmed[i] - '0');
                    }
                    pos = dEnd;
                }
            }
        }
    }

    if (pos < trimmed.size() && trimmed[pos] != 'T') {
        char32_t cp = 0;
        (void)muzaiten::native::decodeUtf8(trimmed, pos, cp);
        if (!muzaiten::native::isUnicodeSpace(cp)) {
            return false;
        }
    }
    yearOut = y;
    monthOut = mo;
    dayOut = d;
    return true;
}

std::string formatYmd(int y, int mo, int d)
{
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", y, mo, d);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::string formatYm(int y, int mo)
{
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d", y, mo);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::string formatY(int y)
{
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%04d", y);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

} // namespace

std::string title(const Track &track)
{
    if (!muzaiten::native::trimUnicode(track.title).empty()) {
        return track.title;
    }
    const std::string &file = track.filename.empty() ? track.path : track.filename;
    const std::string base = completeBaseNameOf(file);
    return base.empty() ? file : base;
}

std::string artist(const Track &track)
{
    return muzaiten::native::trimUnicode(track.albumArtistName).empty()
        ? track.artistName
        : track.albumArtistName;
}

std::string year(const Track &track)
{
    for (const std::string_view candidate : {std::string_view(track.originalDate), std::string_view(track.date)}) {
        const std::string trimmed = muzaiten::native::trimUnicode(candidate);
        if (!trimmed.empty()) {
            // Take up to 4 UTF-8 code points (usually 4 ASCII digits).
            std::size_t offset = 0;
            char32_t cp = 0;
            for (int count = 0; count < 4 && offset < trimmed.size(); ++count) {
                offset += muzaiten::native::decodeUtf8(trimmed, offset, cp);
            }
            return trimmed.substr(0, offset);
        }
    }
    return {};
}

std::string isoDate(std::string_view raw)
{
    const std::string trimmed = muzaiten::native::trimUnicode(raw);
    if (trimmed.empty()) {
        return {};
    }

    int y = 0;
    int mo = 0;
    int d = 0;
    if (parseIsoDatePrefix(trimmed, y, mo, d)) {
        if (y >= 1000 && y <= 9999) {
            if (mo >= 1 && mo <= 12) {
                if (d >= 1 && d <= 31 && isValidCalendarDate(y, mo, d)) {
                    return formatYmd(y, mo, d);
                }
                return formatYm(y, mo);
            }
            return formatY(y);
        }
    }

    if (trimmed.size() == 8 && isAllAsciiDigits(trimmed)) {
        y = (trimmed[0] - '0') * 1000 + (trimmed[1] - '0') * 100 + (trimmed[2] - '0') * 10 + (trimmed[3] - '0');
        mo = (trimmed[4] - '0') * 10 + (trimmed[5] - '0');
        d = (trimmed[6] - '0') * 10 + (trimmed[7] - '0');
        if (y >= 1000 && y <= 9999) {
            if (mo >= 1 && mo <= 12) {
                if (d >= 1 && d <= 31 && isValidCalendarDate(y, mo, d)) {
                    return formatYmd(y, mo, d);
                }
                return formatYm(y, mo);
            }
            return formatY(y);
        }
    }

    if (trimmed.size() >= 4 && isAllAsciiDigits(std::string_view(trimmed).substr(0, 4))) {
        return trimmed.substr(0, 4);
    }
    return trimmed;
}

std::string displayDate(std::string_view originalDate, std::string_view fallbackDate)
{
    const std::string orig = isoDate(originalDate);
    const std::string fallback = isoDate(fallbackDate);
    if (orig.empty()) {
        return fallback;
    }
    if (fallback.size() > orig.size() && orig.size() >= 4
        && fallback.starts_with(orig.substr(0, 4) + '-')) {
        return fallback;
    }
    return orig;
}

std::string date(const Track &track)
{
    return displayDate(track.originalDate, track.date);
}

} // namespace trackdisplay
