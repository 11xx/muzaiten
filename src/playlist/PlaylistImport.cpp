#include "playlist/PlaylistImport.h"

#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace PlaylistImport {

namespace {

// "Artist - Title" separators, tried in order: spaced hyphen, en dash, em dash.
constexpr std::array<std::string_view, 3> kArtistTitleSeparators = {
    " - ",
    " \xE2\x80\x93 ",
    " \xE2\x80\x94 ",
};

bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool isAsciiDigitCp(char32_t c) noexcept
{
    return c >= U'0' && c <= U'9';
}

bool isWordChar(char32_t c) noexcept
{
    return muzaiten::native::isUnicodeLetterOrNumber(c) || c == U'_';
}

bool parseInt64Strict(std::string_view text, std::int64_t &out) noexcept
{
    if (text.empty()) {
        return false;
    }
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

std::string fileNameOf(std::string_view path)
{
    return std::filesystem::path(std::string(path)).filename().string();
}

std::string completeBaseNameOf(std::string_view path)
{
    const std::string name = fileNameOf(path);
    const std::size_t dot = name.rfind('.');
    return dot != std::string::npos ? name.substr(0, dot) : name;
}

std::string suffixOf(std::string_view path)
{
    const std::string name = fileNameOf(path);
    const std::size_t dot = name.rfind('.');
    return dot != std::string::npos ? name.substr(dot + 1) : std::string{};
}

std::string jsonStringField(const muzaiten::native::Json &obj, std::string_view key)
{
    if (const auto *field = muzaiten::native::findField(obj, key); field != nullptr && field->is_string()) {
        return field->get<std::string>();
    }
    return {};
}

std::string_view firstLineOf(std::string_view text) noexcept
{
    const std::size_t nl = text.find('\n');
    return nl == std::string_view::npos ? text : text.substr(0, nl);
}

// Words that mark a parenthesized segment as packaging noise rather than part
// of the title ("(Official Video)", "[Remastered 2011]", "(feat. X)" ...).
bool isNoiseSegment(std::string_view segment)
{
    static constexpr std::array<std::string_view, 29> kNoiseWords = {
        "feat",       "ft",
        "featuring",  "official",
        "video",      "audio",
        "lyric",      "lyrics",
        "visualizer", "remaster",
        "remastered", "mono",
        "stereo",     "live",
        "version",    "edit",
        "mix",        "hd",
        "hq",         "mv",
        "explicit",   "clean",
        "censored",   "uncensored",
        "dirty",      "radio",
        "bonus",      "deluxe",
        "single",
    };
    const std::string lower = muzaiten::native::toLowerUnicode(segment);
    const std::size_t n = lower.size();
    std::size_t i = 0;
    while (i < n) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(lower, i, cp);
        if (!isWordChar(cp)) {
            i += step;
            continue;
        }
        const std::size_t start = i;
        while (i < n) {
            char32_t wcp = 0;
            const std::size_t wstep = muzaiten::native::decodeUtf8(lower, i, wcp);
            if (!isWordChar(wcp)) {
                break;
            }
            i += wstep;
        }
        const std::string_view word(lower.data() + start, i - start);
        if (word == "album" || word == "full") {
            return true;
        }
        for (const std::string_view kw : kNoiseWords) {
            if (word == kw) {
                return true;
            }
        }
        if (word == "out" && i + 4 <= n && lower[i] == ' '
            && std::string_view(lower.data() + i + 1, 3) == "now") {
            if (i + 4 == n) {
                return true;
            }
            char32_t nextCp = 0;
            (void)muzaiten::native::decodeUtf8(lower, i + 4, nextCp);
            if (!isWordChar(nextCp)) {
                return true;
            }
        }
    }
    return false;
}

std::string stripLeadingTrackNumber(const std::string &line)
{
    // "07. ", "7) ", "12 - ", "03: ": common copy-paste numbering.
    const std::size_t n = line.size();
    std::size_t pos = 0;
    while (pos < n) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(line, pos, cp);
        if (!muzaiten::native::isUnicodeSpace(cp)) {
            break;
        }
        pos += step;
    }
    const std::size_t digitStart = pos;
    while (pos < n && isAsciiDigit(line[pos]) && (pos - digitStart) < 4) {
        ++pos;
    }
    if (pos == digitStart) {
        return line;
    }
    if (pos < n && isAsciiDigit(line[pos])) {
        return line;
    }
    while (pos < n) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(line, pos, cp);
        if (!muzaiten::native::isUnicodeSpace(cp)) {
            break;
        }
        pos += step;
    }
    if (pos >= n) {
        return line;
    }
    const char sep = line[pos];
    if (sep != '.' && sep != ')' && sep != ':' && sep != '-') {
        return line;
    }
    ++pos;
    const std::size_t wsStart = pos;
    while (pos < n) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(line, pos, cp);
        if (!muzaiten::native::isUnicodeSpace(cp)) {
            break;
        }
        pos += step;
    }
    if (pos == wsStart) {
        return line;
    }
    return line.substr(pos);
}

std::string stripTrailingDuration(const std::string &line)
{
    // Trailing "3:45", "(3:45)" or "[1:02:33]" from tracklist copy-paste.
    std::vector<char32_t> cps;
    std::vector<std::size_t> offsets;
    cps.reserve(line.size());
    offsets.reserve(line.size() + 1);
    std::size_t bytePos = 0;
    while (bytePos < line.size()) {
        offsets.push_back(bytePos);
        char32_t cp = 0;
        bytePos += muzaiten::native::decodeUtf8(line, bytePos, cp);
        cps.push_back(cp);
    }
    offsets.push_back(line.size());

    std::size_t end = cps.size();
    while (end > 0 && muzaiten::native::isUnicodeSpace(cps[end - 1])) {
        --end;
    }
    if (end > 0 && (cps[end - 1] == U')' || cps[end - 1] == U']')) {
        --end;
    }
    if (end < 4) {
        return line;
    }
    // Parse trailing :SS (2 digits)
    if (!isAsciiDigitCp(cps[end - 1]) || !isAsciiDigitCp(cps[end - 2]) || cps[end - 3] != U':') {
        return line;
    }
    std::size_t pos = end - 3;
    // Count 1-2 digits before ':'
    std::size_t digits = 0;
    while (pos > 0 && isAsciiDigitCp(cps[pos - 1]) && digits < 2) {
        --pos;
        ++digits;
    }
    if (digits == 0) {
        return line;
    }
    // Optional HH: prefix if digits == 2 and preceded by ':'
    if (digits == 2 && pos > 0 && cps[pos - 1] == U':') {
        std::size_t hourPos = pos - 1;
        std::size_t hourDigits = 0;
        while (hourPos > 0 && isAsciiDigitCp(cps[hourPos - 1]) && hourDigits < 2) {
            --hourPos;
            ++hourDigits;
        }
        if (hourDigits > 0) {
            pos = hourPos;
        }
    }
    const auto isPrefixChar = [](char32_t c) {
        return muzaiten::native::isUnicodeSpace(c) || c == U'(' || c == U'[';
    };
    const std::size_t prefixEnd = pos;
    while (pos > 0 && isPrefixChar(cps[pos - 1])) {
        --pos;
    }
    if (pos == prefixEnd) {
        return line;
    }
    return line.substr(0, offsets[pos]);
}

// Minimal RFC-ish csv line splitter (handles quoted fields with "" escapes).
std::vector<std::string> splitCsvLine(std::string_view line)
{
    std::vector<std::string> fields;
    std::string current;
    bool inQuotes = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    current.push_back('"');
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                current.push_back(c);
            }
        } else if (c == '"') {
            inQuotes = true;
        } else if (c == ',') {
            fields.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    fields.push_back(std::move(current));
    return fields;
}

std::vector<ImportEntry> parsePlainText(std::string_view text, const std::atomic_bool *cancelled)
{
    std::vector<ImportEntry> entries;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const std::size_t nl = text.find('\n', pos);
        const std::string_view raw = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        const std::string line = muzaiten::native::trimUnicode(raw);
        if (!line.empty() && line.front() != '#') {
            entries.push_back(parseLine(line));
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return entries;
}

std::vector<ImportEntry> parseM3u(std::string_view text, const std::atomic_bool *cancelled)
{
    std::vector<ImportEntry> entries;
    ImportEntry pending;     // filled by #EXTINF, consumed by the next path line
    bool havePending = false;

    std::size_t pos = 0;
    while (pos <= text.size()) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const std::size_t nl = text.find('\n', pos);
        const std::string_view raw = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        const std::string line = muzaiten::native::trimUnicode(raw);
        if (!line.empty()) {
            if (line.front() == '#') {
                if (line.starts_with("#EXTINF:")) {
                    std::size_t p = 8;
                    const std::size_t n = line.size();
                    while (p < n) {
                        char32_t cp = 0;
                        const std::size_t step = muzaiten::native::decodeUtf8(line, p, cp);
                        if (!muzaiten::native::isUnicodeSpace(cp)) {
                            break;
                        }
                        p += step;
                    }
                    const std::size_t numStart = p;
                    if (p < n && line[p] == '-') {
                        ++p;
                    }
                    const std::size_t digitsStart = p;
                    while (p < n && isAsciiDigit(line[p])) {
                        ++p;
                    }
                    if (p > digitsStart) {
                        const std::size_t comma = line.find(',', p);
                        if (comma != std::string::npos) {
                            std::int64_t secs = 0;
                            (void)parseInt64Strict(std::string_view(line.data() + numStart, p - numStart), secs);
                            pending = parseLine(muzaiten::native::trimUnicode(std::string_view(line).substr(comma + 1)));
                            pending.durationMs = secs > 0 ? secs * 1000 : 0;
                            havePending = true;
                        }
                    }
                }
            } else {
                // A non-comment line is a path/URI.
                ImportEntry entry = havePending ? pending : ImportEntry{};
                if (!havePending) {
                    // Bare path with no EXTINF: guess from the basename.
                    entry = parseLine(completeBaseNameOf(line));
                }
                entry.directPath = line;
                if (entry.rawLine.empty()) {
                    entry.rawLine = line;
                }
                entries.push_back(std::move(entry));
                havePending = false;
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return entries;
}

std::vector<ImportEntry> parseCsv(std::string_view text, const std::atomic_bool *cancelled)
{
    std::vector<ImportEntry> entries;

    // Map header names -> column indices (case-insensitive, csv export aliases).
    const std::vector<std::string> header = splitCsvLine(muzaiten::native::trimUnicode(firstLineOf(text)));
    int titleCol = -1, artistCol = -1, albumCol = -1, durationCol = -1, pathCol = -1;
    for (std::size_t i = 0; i < header.size(); ++i) {
        const std::string name = muzaiten::native::toLowerUnicode(muzaiten::native::trimUnicode(header[i]));
        if (name == "title" || name == "track name" || name == "song" || name == "name") {
            titleCol = static_cast<int>(i);
        } else if (name == "artist" || name == "artist name" || name == "artists") {
            artistCol = static_cast<int>(i);
        } else if (name == "album" || name == "album name") {
            albumCol = static_cast<int>(i);
        } else if (name == "duration_ms" || name == "duration") {
            durationCol = static_cast<int>(i);
        } else if (name == "path" || name == "file" || name == "location") {
            pathCol = static_cast<int>(i);
        }
    }
    if (titleCol < 0) {
        return entries;  // not a csv we understand; caller falls back to plain text
    }

    const auto fieldAt = [](const std::vector<std::string> &fields, int idx) -> std::string {
        return (idx >= 0 && static_cast<std::size_t>(idx) < fields.size())
            ? muzaiten::native::trimUnicode(fields[static_cast<std::size_t>(idx)])
            : std::string{};
    };
    bool firstLine = true;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const std::size_t nl = text.find('\n', pos);
        const std::string_view raw = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        if (firstLine) {
            firstLine = false;
        } else {
            const std::string line = muzaiten::native::trimUnicode(raw);
            if (!line.empty()) {
                const std::vector<std::string> fields = splitCsvLine(line);
                ImportEntry entry;
                entry.rawLine = line;
                entry.title = fieldAt(fields, titleCol);
                entry.artist = fieldAt(fields, artistCol);
                entry.album = fieldAt(fields, albumCol);
                entry.directPath = fieldAt(fields, pathCol);
                const std::string duration = fieldAt(fields, durationCol);
                if (!duration.empty()) {
                    std::int64_t value = 0;
                    if (parseInt64Strict(duration, value)) {
                        // Heuristic: our export stores ms; small values are seconds.
                        entry.durationMs = value > 30000 ? value : value * 1000;
                    }
                }
                if (!entry.title.empty() || !entry.directPath.empty()) {
                    entries.push_back(std::move(entry));
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return entries;
}

// Coerce a JSON value to a duration in milliseconds (accepts a number or a numeric
// string; negative/invalid becomes 0).
std::int64_t jsonDurationMs(const muzaiten::native::Json *value)
{
    if (value == nullptr) {
        return 0;
    }
    constexpr double kMaxDurationMs = 86400.0 * 365.0 * 1000.0;
    std::int64_t ms = 0;
    if (value->is_number()) {
        const double raw = value->get<double>();
        if (std::isfinite(raw) && raw > 0.0 && raw <= kMaxDurationMs) {
            ms = static_cast<std::int64_t>(raw);
        }
    } else if (value->is_string()) {
        const std::string &s = value->get_ref<const std::string &>();
        const std::string trimmed = muzaiten::native::trimUnicode(s);
        std::int64_t parsed = 0;
        if (parseInt64Strict(trimmed, parsed)) {
            ms = parsed;
        }
    }
    return ms > 0 ? ms : 0;
}

// JSONL addedAt is a positive, integral Unix timestamp in seconds. Bound it to
// dates representable through year 9999 so malformed producer values cannot
// silently become a plausible historical date.
std::int64_t jsonAddedAt(const muzaiten::native::Json *value)
{
    if (value == nullptr) {
        return 0;
    }
    constexpr std::int64_t kMaxUnixTimestamp = 253402300799;
    if (value->is_number_integer()) {
        const auto seconds = value->get<std::int64_t>();
        return (seconds > 0 && seconds <= kMaxUnixTimestamp) ? seconds : 0;
    }
    if (value->is_number_unsigned()) {
        const auto seconds = value->get<std::uint64_t>();
        return (seconds > 0 && seconds <= static_cast<std::uint64_t>(kMaxUnixTimestamp))
            ? static_cast<std::int64_t>(seconds)
            : 0;
    }
    if (value->is_number_float()) {
        const double seconds = value->get<double>();
        if (!std::isfinite(seconds) || seconds <= 0.0 || seconds > static_cast<double>(kMaxUnixTimestamp)
            || std::trunc(seconds) != seconds) {
            return 0;
        }
        return static_cast<std::int64_t>(seconds);
    }
    if (value->is_string()) {
        const std::string &raw = value->get_ref<const std::string &>();
        const std::string text = muzaiten::native::trimUnicode(raw);
        if (text.empty()) {
            return 0;
        }
        for (const char ch : text) {
            if (!isAsciiDigit(ch)) {
                return 0;
            }
        }
        std::int64_t seconds = 0;
        return parseInt64Strict(text, seconds) && seconds > 0 && seconds <= kMaxUnixTimestamp ? seconds : 0;
    }
    return 0;
}

// JSONL (docs/internals/playlist-import-jsonl.md): one JSON object per line. Blank lines and
// '#'-comment lines are ignored; a malformed line is skipped (never aborts). The
// first content line may be a {"playlist":{...}} header (reported via outHeader).
std::vector<ImportEntry> parseJsonl(std::string_view text, ImportHeader *outHeader,
                                    const std::atomic_bool *cancelled)
{
    std::vector<ImportEntry> entries;
    bool headerEligible = true;  // only the first content line may be the header
    std::size_t pos = 0;
    while (pos <= text.size()) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const std::size_t nl = text.find('\n', pos);
        const std::string_view raw = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        const std::string line = muzaiten::native::trimUnicode(raw);
        if (!line.empty() && line.front() != '#') {
            const auto parsed = muzaiten::native::parseJson(line);
            if (!parsed || !parsed->is_object()) {
                headerEligible = false;  // a content line, just unusable
            } else {
                const muzaiten::native::Json &obj = *parsed;

                bool consumedHeader = false;
                if (headerEligible && obj.size() == 1) {
                    if (const auto *pl = muzaiten::native::getObject(obj, "playlist")) {
                        if (outHeader != nullptr) {
                            outHeader->present = true;
                            outHeader->name = muzaiten::native::trimUnicode(jsonStringField(*pl, "name"));
                            outHeader->comment = muzaiten::native::trimUnicode(jsonStringField(*pl, "comment"));
                        }
                        headerEligible = false;
                        consumedHeader = true;
                    }
                }
                if (!consumedHeader) {
                    headerEligible = false;

                    ImportEntry entry;
                    entry.rawLine = line;
                    entry.title = muzaiten::native::trimUnicode(jsonStringField(obj, "title"));
                    entry.artist = muzaiten::native::trimUnicode(jsonStringField(obj, "artist"));
                    entry.album = muzaiten::native::trimUnicode(jsonStringField(obj, "album"));
                    entry.directPath = muzaiten::native::trimUnicode(jsonStringField(obj, "directPath"));
                    entry.externalId = muzaiten::native::trimUnicode(jsonStringField(obj, "externalId"));
                    entry.comment = muzaiten::native::trimUnicode(jsonStringField(obj, "comment"));
                    entry.durationMs = jsonDurationMs(muzaiten::native::findField(obj, "durationMs"));
                    entry.addedAt = jsonAddedAt(muzaiten::native::findField(obj, "addedAt"));
                    if (!entry.title.empty() || !entry.directPath.empty()) {
                        entries.push_back(std::move(entry));
                    }
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return entries;
}

} // namespace

Format detectFormat(const std::string &text)
{
    const std::string head = muzaiten::native::trimUnicode(std::string_view(text).substr(0, 4096));
    if (head.starts_with("#EXTM3U") || head.find("#EXTINF:") != std::string::npos) {
        return Format::M3U;
    }
    // First content line (skipping blanks and '#' comments) starting with '{' -> JSONL.
    for (const std::string_view raw : muzaiten::native::split(head, '\n', true)) {
        const std::string t = muzaiten::native::trimUnicode(raw);
        if (t.empty() || t.front() == '#') {
            continue;
        }
        if (t.front() == '{') {
            return Format::Jsonl;
        }
        break;  // first real line isn't a JSON object
    }
    const std::string firstLine = muzaiten::native::toLowerUnicode(firstLineOf(head));
    if (firstLine.find(',') != std::string::npos
        && (firstLine.find("title") != std::string::npos || firstLine.find("track name") != std::string::npos)
        && firstLine.find("artist") != std::string::npos) {
        return Format::Csv;
    }
    return Format::PlainText;
}

ImportEntry parseLine(const std::string &line)
{
    ImportEntry entry;
    entry.rawLine = muzaiten::native::trimUnicode(line);

    std::string work = stripTrailingDuration(stripLeadingTrackNumber(entry.rawLine));
    work = muzaiten::native::trimUnicode(work);

    for (const std::string_view sep : kArtistTitleSeparators) {
        const std::size_t idx = work.find(sep);
        if (idx != std::string::npos && idx > 0) {
            entry.artist = muzaiten::native::trimUnicode(std::string_view(work).substr(0, idx));
            entry.title = muzaiten::native::trimUnicode(std::string_view(work).substr(idx + sep.size()));
            return entry;
        }
    }
    entry.title = std::move(work);
    return entry;
}

std::vector<ImportEntry> parse(const std::string &text, Format format, ImportHeader *outHeader,
                               const std::atomic_bool *cancelled)
{
    if (outHeader != nullptr) {
        *outHeader = ImportHeader{};
    }
    if (format == Format::Auto) {
        format = detectFormat(text);
    }
    switch (format) {
    case Format::M3U:
        return parseM3u(text, cancelled);
    case Format::Jsonl:
        return parseJsonl(text, outHeader, cancelled);
    case Format::Csv: {
        std::vector<ImportEntry> entries = parseCsv(text, cancelled);
        // A "csv" without a usable header degrades to plain text.
        return entries.empty() ? parsePlainText(text, cancelled) : entries;
    }
    case Format::PlainText:
    case Format::Auto:
        break;
    }
    return parsePlainText(text, cancelled);
}

std::vector<ImportEntry> parseFile(const std::string &filePath, std::string *errorOut,
                                   ImportHeader *outHeader)
{
    const std::filesystem::path fsPath(filePath);
    const auto contents = muzaiten::native::readFileText(fsPath);
    if (!contents) {
        if (errorOut != nullptr) {
            *errorOut = contents.error();
        }
        return {};
    }
    return parse(*contents, formatForPath(filePath), outHeader);
}

Format formatForPath(const std::string &filePath)
{
    const std::string ext = muzaiten::native::toLowerAscii(suffixOf(filePath));
    if (ext == "m3u" || ext == "m3u8") {
        return Format::M3U;
    }
    if (ext == "csv") {
        return Format::Csv;
    }
    if (ext == "jsonl" || ext == "ndjson") {
        return Format::Jsonl;
    }
    return Format::Auto;
}

std::string normalizeForMatch(const std::string &text)
{
    // NFKD then drop combining marks -> strips diacritics; punctuation -> space.
    const std::string decomposed = muzaiten::native::toLowerUnicode(muzaiten::native::normalizeNfkd(text));
    std::string out;
    out.reserve(decomposed.size());
    bool lastWasSpace = true;
    std::size_t pos = 0;
    while (pos < decomposed.size()) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(decomposed, pos, cp);
        if (muzaiten::native::isUnicodeNonSpacingMark(cp)) {
            pos += step;
            continue;
        }
        if (muzaiten::native::isUnicodeLetterOrNumber(cp)) {
            out.append(decomposed.data() + pos, step);
            lastWasSpace = false;
        } else if (!lastWasSpace) {
            out.push_back(' ');
            lastWasSpace = true;
        }
        pos += step;
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string stripTitleNoise(const std::string &title)
{
    std::string work = title;

    // Remove parenthesized/bracketed segments that are packaging noise.
    std::size_t offset = 0;
    while (offset < work.size()) {
        std::size_t open = std::string::npos;
        for (std::size_t i = offset; i < work.size(); ++i) {
            const char ch = work[i];
            if (ch == '(' || ch == '[') {
                open = i;
                break;
            }
        }
        if (open == std::string::npos) {
            break;
        }
        std::size_t close = std::string::npos;
        for (std::size_t i = open + 1; i < work.size(); ++i) {
            const char ch = work[i];
            if (ch == ')' || ch == ']') {
                close = i;
                break;
            }
        }
        if (close == std::string::npos) {
            break;
        }
        if (isNoiseSegment(std::string_view(work).substr(open + 1, close - open - 1))) {
            work.erase(open, close - open + 1);
            offset = open;
        } else {
            offset = close + 1;
        }
    }

    // Trailing unbracketed "feat./ft. ..." tail. Decode code points with original
    // byte offsets so case conversion cannot shift truncation positions.
    std::vector<char32_t> cps;
    std::vector<std::size_t> offsets;
    cps.reserve(work.size());
    offsets.reserve(work.size() + 1);
    std::size_t bytePos = 0;
    while (bytePos < work.size()) {
        offsets.push_back(bytePos);
        char32_t cp = 0;
        bytePos += muzaiten::native::decodeUtf8(work, bytePos, cp);
        cps.push_back(muzaiten::native::toLowerCodePoint(cp));
    }
    offsets.push_back(work.size());

    const auto matchesAsciiPrefix = [&](std::size_t idx, std::string_view kw) -> bool {
        if (idx + kw.size() > cps.size()) {
            return false;
        }
        for (std::size_t k = 0; k < kw.size(); ++k) {
            if (cps[idx + k] != static_cast<char32_t>(static_cast<unsigned char>(kw[k]))) {
                return false;
            }
        }
        return true;
    };

    const std::size_t n = cps.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0 && isWordChar(cps[i - 1])) {
            continue;
        }
        std::size_t kwLen = 0;
        if (matchesAsciiPrefix(i, "featuring")) {
            kwLen = 9;
        } else if (matchesAsciiPrefix(i, "feat")) {
            kwLen = 4;
        } else if (matchesAsciiPrefix(i, "ft")) {
            kwLen = 2;
        }
        if (kwLen == 0) {
            continue;
        }
        std::size_t after = i + kwLen;
        if (after < n && cps[after] == U'.') {
            ++after;
        }
        if (after < n && muzaiten::native::isUnicodeSpace(cps[after])) {
            work.resize(offsets[i]);
            break;
        }
    }

    return muzaiten::native::simplified(work);
}

} // namespace PlaylistImport
