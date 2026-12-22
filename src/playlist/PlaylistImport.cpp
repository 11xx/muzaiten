#include "playlist/PlaylistImport.h"

#include "native/Fs.h"
#include "native/Json.h"

#include <QStringTokenizer>

#include <array>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>

namespace PlaylistImport {

namespace {

// "Artist - Title" separators, tried in order: spaced hyphen, en dash, em dash.
const QStringList kArtistTitleSeparators = {
    QStringLiteral(" - "), QStringLiteral(" – "), QStringLiteral(" — "),
};

bool isAsciiDigit(QChar c) noexcept
{
    return c.unicode() >= '0' && c.unicode() <= '9';
}

bool isWordChar(QChar c) noexcept
{
    return c.isLetterOrNumber() || c == QLatin1Char('_');
}

QString fileNameOf(const QString &path)
{
    const QByteArray bytes = path.toUtf8();
    const std::string name = std::filesystem::path(
                                 std::string(bytes.constData(), static_cast<std::size_t>(bytes.size())))
                                 .filename()
                                 .string();
    return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
}

QString completeBaseNameOf(const QString &path)
{
    const QString name = fileNameOf(path);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    return dot >= 0 ? name.left(dot) : name;
}

QString suffixOf(const QString &path)
{
    const QString name = fileNameOf(path);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    return dot >= 0 ? name.mid(dot + 1) : QString();
}

QString jsonStringField(const muzaiten::native::Json &obj, std::string_view key)
{
    if (const auto *field = muzaiten::native::findField(obj, key); field != nullptr && field->is_string()) {
        const std::string &s = field->get_ref<const std::string &>();
        return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
    }
    return {};
}

// Words that mark a parenthesized segment as packaging noise rather than part
// of the title ("(Official Video)", "[Remastered 2011]", "(feat. X)" ...).
bool isNoiseSegment(const QString &segment)
{
    static const std::array<QLatin1StringView, 29> kNoiseWords = {
        QLatin1StringView("feat"),       QLatin1StringView("ft"),
        QLatin1StringView("featuring"),  QLatin1StringView("official"),
        QLatin1StringView("video"),      QLatin1StringView("audio"),
        QLatin1StringView("lyric"),      QLatin1StringView("lyrics"),
        QLatin1StringView("visualizer"), QLatin1StringView("remaster"),
        QLatin1StringView("remastered"), QLatin1StringView("mono"),
        QLatin1StringView("stereo"),     QLatin1StringView("live"),
        QLatin1StringView("version"),    QLatin1StringView("edit"),
        QLatin1StringView("mix"),        QLatin1StringView("hd"),
        QLatin1StringView("hq"),         QLatin1StringView("mv"),
        QLatin1StringView("explicit"),   QLatin1StringView("clean"),
        QLatin1StringView("censored"),   QLatin1StringView("uncensored"),
        QLatin1StringView("dirty"),      QLatin1StringView("radio"),
        QLatin1StringView("bonus"),      QLatin1StringView("deluxe"),
        QLatin1StringView("single"),
    };
    const QString lower = segment.toLower();
    const qsizetype n = lower.size();
    qsizetype i = 0;
    while (i < n) {
        if (!isWordChar(lower.at(i))) {
            ++i;
            continue;
        }
        const qsizetype start = i;
        while (i < n && isWordChar(lower.at(i))) {
            ++i;
        }
        const QStringView word(lower.constData() + start, i - start);
        if (word == QLatin1StringView("album") || word == QLatin1StringView("full")) {
            return true;
        }
        for (const auto &kw : kNoiseWords) {
            if (word == kw) {
                return true;
            }
        }
        if (word == QLatin1StringView("out") && i + 4 <= n
            && lower.at(i) == QLatin1Char(' ')
            && QStringView(lower.constData() + i + 1, 3) == QLatin1StringView("now")
            && (i + 4 == n || !isWordChar(lower.at(i + 4)))) {
            return true;
        }
    }
    return false;
}

QString stripLeadingTrackNumber(QString line)
{
    // "07. ", "7) ", "12 - ", "03: ": common copy-paste numbering.
    const qsizetype n = line.size();
    qsizetype pos = 0;
    while (pos < n && line.at(pos).isSpace()) {
        ++pos;
    }
    const qsizetype digitStart = pos;
    while (pos < n && isAsciiDigit(line.at(pos)) && (pos - digitStart) < 4) {
        ++pos;
    }
    if (pos == digitStart) {
        return line;
    }
    if (pos < n && isAsciiDigit(line.at(pos))) {
        return line;
    }
    while (pos < n && line.at(pos).isSpace()) {
        ++pos;
    }
    if (pos >= n) {
        return line;
    }
    const QChar sep = line.at(pos);
    if (sep != QLatin1Char('.') && sep != QLatin1Char(')')
        && sep != QLatin1Char(':') && sep != QLatin1Char('-')) {
        return line;
    }
    ++pos;
    const qsizetype wsStart = pos;
    while (pos < n && line.at(pos).isSpace()) {
        ++pos;
    }
    if (pos == wsStart) {
        return line;
    }
    return line.mid(pos);
}

QString stripTrailingDuration(QString line)
{
    // Trailing "3:45", "(3:45)" or "[1:02:33]" from tracklist copy-paste.
    qsizetype end = line.size();
    while (end > 0 && line.at(end - 1).isSpace()) {
        --end;
    }
    if (end > 0 && (line.at(end - 1) == QLatin1Char(')') || line.at(end - 1) == QLatin1Char(']'))) {
        --end;
    }
    if (end < 4) {
        return line;
    }
    // Parse trailing :SS (2 digits)
    if (!isAsciiDigit(line.at(end - 1)) || !isAsciiDigit(line.at(end - 2))
        || line.at(end - 3) != QLatin1Char(':')) {
        return line;
    }
    qsizetype pos = end - 3;
    // Count 1-2 digits before ':'
    qsizetype digits = 0;
    while (pos > 0 && isAsciiDigit(line.at(pos - 1)) && digits < 2) {
        --pos;
        ++digits;
    }
    if (digits == 0) {
        return line;
    }
    // Optional HH: prefix if digits == 2 and preceded by ':'
    if (digits == 2 && pos > 0 && line.at(pos - 1) == QLatin1Char(':')) {
        qsizetype hourPos = pos - 1;
        qsizetype hourDigits = 0;
        while (hourPos > 0 && isAsciiDigit(line.at(hourPos - 1)) && hourDigits < 2) {
            --hourPos;
            ++hourDigits;
        }
        if (hourDigits > 0) {
            pos = hourPos;
        }
    }
    const auto isPrefixChar = [](QChar c) {
        return c.isSpace() || c == QLatin1Char('(') || c == QLatin1Char('[');
    };
    const qsizetype prefixEnd = pos;
    while (pos > 0 && isPrefixChar(line.at(pos - 1))) {
        --pos;
    }
    if (pos == prefixEnd) {
        return line;
    }
    return line.left(pos);
}

// Minimal RFC-ish csv line splitter (handles quoted fields with "" escapes).
QStringList splitCsvLine(const QString &line)
{
    QStringList fields;
    QString current;
    bool inQuotes = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar c = line.at(i);
        if (inQuotes) {
            if (c == QLatin1Char('"')) {
                if (i + 1 < line.size() && line.at(i + 1) == QLatin1Char('"')) {
                    current.append(QLatin1Char('"'));
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                current.append(c);
            }
        } else if (c == QLatin1Char('"')) {
            inQuotes = true;
        } else if (c == QLatin1Char(',')) {
            fields.append(current);
            current.clear();
        } else {
            current.append(c);
        }
    }
    fields.append(current);
    return fields;
}

QVector<ImportEntry> parsePlainText(const QString &text, const std::atomic_bool *cancelled)
{
    QVector<ImportEntry> entries;
    for (const QStringView raw : QStringTokenizer{text, QLatin1Char('\n')}) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const QString line = raw.trimmed().toString();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        entries.append(parseLine(line));
    }
    return entries;
}

QVector<ImportEntry> parseM3u(const QString &text, const std::atomic_bool *cancelled)
{
    QVector<ImportEntry> entries;
    ImportEntry pending;     // filled by #EXTINF, consumed by the next path line
    bool havePending = false;

    for (const QStringView raw : QStringTokenizer{text, QLatin1Char('\n')}) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const QString line = raw.trimmed().toString();
        if (line.isEmpty()) {
            continue;
        }
        if (line.startsWith(QLatin1Char('#'))) {
            if (line.startsWith(QLatin1StringView("#EXTINF:"))) {
                qsizetype pos = 8;
                const qsizetype n = line.size();
                while (pos < n && line.at(pos).isSpace()) {
                    ++pos;
                }
                const qsizetype numStart = pos;
                if (pos < n && line.at(pos) == QLatin1Char('-')) {
                    ++pos;
                }
                const qsizetype digitsStart = pos;
                while (pos < n && isAsciiDigit(line.at(pos))) {
                    ++pos;
                }
                if (pos > digitsStart) {
                    const qsizetype comma = line.indexOf(QLatin1Char(','), pos);
                    if (comma >= 0) {
                        const qint64 secs = QStringView(line.constData() + numStart, pos - numStart).toLongLong();
                        pending = parseLine(line.mid(comma + 1).trimmed());
                        pending.durationMs = secs > 0 ? secs * 1000 : 0;
                        havePending = true;
                    }
                }
            }
            continue;
        }
        // A non-comment line is a path/URI.
        ImportEntry entry = havePending ? pending : ImportEntry{};
        if (!havePending) {
            // Bare path with no EXTINF: guess from the basename.
            entry = parseLine(completeBaseNameOf(line));
        }
        entry.directPath = line;
        if (entry.rawLine.isEmpty()) {
            entry.rawLine = line;
        }
        entries.append(entry);
        havePending = false;
    }
    return entries;
}

QVector<ImportEntry> parseCsv(const QString &text, const std::atomic_bool *cancelled)
{
    QVector<ImportEntry> entries;

    // Map header names → column indices (case-insensitive, csv export aliases).
    const QStringList header = splitCsvLine(text.section(QLatin1Char('\n'), 0, 0).trimmed());
    int titleCol = -1, artistCol = -1, albumCol = -1, durationCol = -1, pathCol = -1;
    for (int i = 0; i < header.size(); ++i) {
        const QString name = header.at(i).trimmed().toLower();
        if (name == QStringLiteral("title") || name == QStringLiteral("track name")
            || name == QStringLiteral("song") || name == QStringLiteral("name")) {
            titleCol = i;
        } else if (name == QStringLiteral("artist") || name == QStringLiteral("artist name")
                   || name == QStringLiteral("artists")) {
            artistCol = i;
        } else if (name == QStringLiteral("album") || name == QStringLiteral("album name")) {
            albumCol = i;
        } else if (name == QStringLiteral("duration_ms") || name == QStringLiteral("duration")) {
            durationCol = i;
        } else if (name == QStringLiteral("path") || name == QStringLiteral("file")
                   || name == QStringLiteral("location")) {
            pathCol = i;
        }
    }
    if (titleCol < 0) {
        return entries;  // not a csv we understand; caller falls back to plain text
    }

    const auto fieldAt = [](const QStringList &fields, int idx) {
        return (idx >= 0 && idx < fields.size()) ? fields.at(idx).trimmed() : QString();
    };
    bool firstLine = true;
    for (const QStringView raw : QStringTokenizer{text, QLatin1Char('\n')}) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        if (firstLine) {
            firstLine = false;
            continue;
        }
        const QString line = raw.trimmed().toString();
        if (line.isEmpty()) {
            continue;
        }
        const QStringList fields = splitCsvLine(line);
        ImportEntry entry;
        entry.rawLine = line;
        entry.title = fieldAt(fields, titleCol);
        entry.artist = fieldAt(fields, artistCol);
        entry.album = fieldAt(fields, albumCol);
        entry.directPath = fieldAt(fields, pathCol);
        const QString duration = fieldAt(fields, durationCol);
        if (!duration.isEmpty()) {
            bool ok = false;
            const qint64 value = duration.toLongLong(&ok);
            if (ok) {
                // Heuristic: our export stores ms; small values are seconds.
                entry.durationMs = value > 30000 ? value : value * 1000;
            }
        }
        if (entry.title.isEmpty() && entry.directPath.isEmpty()) {
            continue;
        }
        entries.append(entry);
    }
    return entries;
}

// Coerce a JSON value to a duration in milliseconds (accepts a number or a numeric
// string; negative/invalid becomes 0).
qint64 jsonDurationMs(const muzaiten::native::Json *value)
{
    if (value == nullptr) {
        return 0;
    }
    constexpr double kMaxDurationMs = 86400.0 * 365.0 * 1000.0;
    qint64 ms = 0;
    if (value->is_number()) {
        const double raw = value->get<double>();
        if (std::isfinite(raw) && raw > 0.0 && raw <= kMaxDurationMs) {
            ms = static_cast<qint64>(raw);
        }
    } else if (value->is_string()) {
        const std::string &s = value->get_ref<const std::string &>();
        ms = QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())).toLongLong();
    }
    return ms > 0 ? ms : 0;
}

// JSONL addedAt is a positive, integral Unix timestamp in seconds. Bound it to
// dates representable through year 9999 so malformed producer values cannot
// silently become a plausible historical date.
qint64 jsonAddedAt(const muzaiten::native::Json *value)
{
    if (value == nullptr) {
        return 0;
    }
    constexpr qint64 kMaxUnixTimestamp = 253402300799;
    if (value->is_number_integer()) {
        const auto seconds = value->get<std::int64_t>();
        return (seconds > 0 && seconds <= kMaxUnixTimestamp) ? static_cast<qint64>(seconds) : 0;
    }
    if (value->is_number_unsigned()) {
        const auto seconds = value->get<std::uint64_t>();
        return (seconds > 0 && seconds <= static_cast<std::uint64_t>(kMaxUnixTimestamp))
            ? static_cast<qint64>(seconds)
            : 0;
    }
    if (value->is_number_float()) {
        const double seconds = value->get<double>();
        if (!std::isfinite(seconds) || seconds <= 0.0 || seconds > static_cast<double>(kMaxUnixTimestamp)
            || std::trunc(seconds) != seconds) {
            return 0;
        }
        return static_cast<qint64>(seconds);
    }
    if (value->is_string()) {
        const std::string &raw = value->get_ref<const std::string &>();
        const QString text = QString::fromUtf8(raw.data(), static_cast<qsizetype>(raw.size())).trimmed();
        if (text.isEmpty()) {
            return 0;
        }
        for (const QChar ch : text) {
            if (!isAsciiDigit(ch)) {
                return 0;
            }
        }
        bool ok = false;
        const qint64 seconds = text.toLongLong(&ok);
        return ok && seconds > 0 && seconds <= kMaxUnixTimestamp ? seconds : 0;
    }
    return 0;
}

// JSONL (docs/playlist-import-jsonl.md): one JSON object per line. Blank lines and
// '#'-comment lines are ignored; a malformed line is skipped (never aborts). The
// first content line may be a {"playlist":{...}} header (reported via outHeader).
QVector<ImportEntry> parseJsonl(const QString &text, ImportHeader *outHeader,
                                const std::atomic_bool *cancelled)
{
    QVector<ImportEntry> entries;
    bool headerEligible = true;  // only the first content line may be the header
    for (const QStringView raw : QStringTokenizer{text, QLatin1Char('\n')}) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const QString line = raw.trimmed().toString();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const QByteArray utf8 = line.toUtf8();
        const auto parsed = muzaiten::native::parseJson(
            std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (!parsed || !parsed->is_object()) {
            headerEligible = false;  // a content line, just unusable
            continue;
        }
        const muzaiten::native::Json &obj = *parsed;

        if (headerEligible && obj.size() == 1) {
            if (const auto *pl = muzaiten::native::getObject(obj, "playlist")) {
                if (outHeader != nullptr) {
                    outHeader->present = true;
                    outHeader->name = jsonStringField(*pl, "name").trimmed();
                    outHeader->comment = jsonStringField(*pl, "comment").trimmed();
                }
                headerEligible = false;
                continue;
            }
        }
        headerEligible = false;

        ImportEntry entry;
        entry.rawLine = line;
        entry.title = jsonStringField(obj, "title").trimmed();
        entry.artist = jsonStringField(obj, "artist").trimmed();
        entry.album = jsonStringField(obj, "album").trimmed();
        entry.directPath = jsonStringField(obj, "directPath").trimmed();
        entry.externalId = jsonStringField(obj, "externalId").trimmed();
        entry.comment = jsonStringField(obj, "comment").trimmed();
        entry.durationMs = jsonDurationMs(muzaiten::native::findField(obj, "durationMs"));
        entry.addedAt = jsonAddedAt(muzaiten::native::findField(obj, "addedAt"));
        if (entry.title.isEmpty() && entry.directPath.isEmpty()) {
            continue;  // nothing to match on
        }
        entries.append(entry);
    }
    return entries;
}

} // namespace

Format detectFormat(const QString &text)
{
    const QString head = text.left(4096).trimmed();
    if (head.startsWith(QStringLiteral("#EXTM3U")) || head.contains(QStringLiteral("#EXTINF:"))) {
        return Format::M3U;
    }
    // First content line (skipping blanks and '#' comments) starting with '{' → JSONL.
    for (const QString &raw : head.split(QLatin1Char('\n'))) {
        const QString t = raw.trimmed();
        if (t.isEmpty() || t.startsWith(QLatin1Char('#'))) {
            continue;
        }
        if (t.startsWith(QLatin1Char('{'))) {
            return Format::Jsonl;
        }
        break;  // first real line isn't a JSON object
    }
    const QString firstLine = head.section(QLatin1Char('\n'), 0, 0).toLower();
    if (firstLine.contains(QLatin1Char(','))
        && (firstLine.contains(QStringLiteral("title")) || firstLine.contains(QStringLiteral("track name")))
        && firstLine.contains(QStringLiteral("artist"))) {
        return Format::Csv;
    }
    return Format::PlainText;
}

ImportEntry parseLine(const QString &line)
{
    ImportEntry entry;
    entry.rawLine = line.trimmed();

    QString work = stripTrailingDuration(stripLeadingTrackNumber(entry.rawLine));
    work = work.trimmed();

    for (const QString &sep : kArtistTitleSeparators) {
        const qsizetype idx = work.indexOf(sep);
        if (idx > 0) {
            entry.artist = work.left(idx).trimmed();
            entry.title = work.mid(idx + sep.size()).trimmed();
            return entry;
        }
    }
    entry.title = work;
    return entry;
}

QVector<ImportEntry> parse(const QString &text, Format format, ImportHeader *outHeader,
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
        QVector<ImportEntry> entries = parseCsv(text, cancelled);
        // A "csv" without a usable header degrades to plain text.
        return entries.isEmpty() ? parsePlainText(text, cancelled) : entries;
    }
    case Format::PlainText:
    case Format::Auto:
        break;
    }
    return parsePlainText(text, cancelled);
}

QVector<ImportEntry> parseFile(const QString &filePath, QString *errorOut, ImportHeader *outHeader)
{
    const QByteArray pathBytes = filePath.toUtf8();
    const std::filesystem::path fsPath(
        std::string(pathBytes.constData(), static_cast<std::size_t>(pathBytes.size())));
    const auto contents = muzaiten::native::readFileText(fsPath);
    if (!contents) {
        if (errorOut != nullptr) {
            *errorOut = QString::fromUtf8(contents.error().data(),
                                          static_cast<qsizetype>(contents.error().size()));
        }
        return {};
    }
    const QString text = QString::fromUtf8(contents->data(), static_cast<qsizetype>(contents->size()));
    return parse(text, formatForPath(filePath), outHeader);
}

Format formatForPath(const QString &filePath)
{
    const QString ext = suffixOf(filePath).toLower();
    if (ext == QStringLiteral("m3u") || ext == QStringLiteral("m3u8")) {
        return Format::M3U;
    }
    if (ext == QStringLiteral("csv")) {
        return Format::Csv;
    }
    if (ext == QStringLiteral("jsonl") || ext == QStringLiteral("ndjson")) {
        return Format::Jsonl;
    }
    return Format::Auto;
}

QString normalizeForMatch(const QString &text)
{
    // NFKD then drop combining marks → strips diacritics; punctuation → space.
    const QString decomposed = text.normalized(QString::NormalizationForm_KD).toLower();
    QString out;
    out.reserve(decomposed.size());
    bool lastWasSpace = true;
    for (const QChar c : decomposed) {
        if (c.category() == QChar::Mark_NonSpacing) {
            continue;
        }
        if (c.isLetterOrNumber()) {
            out.append(c);
            lastWasSpace = false;
        } else if (!lastWasSpace) {
            out.append(QLatin1Char(' '));
            lastWasSpace = true;
        }
    }
    return out.trimmed();
}

QString stripTitleNoise(const QString &title)
{
    QString work = title;

    // Remove parenthesized/bracketed segments that are packaging noise.
    qsizetype offset = 0;
    while (offset < work.size()) {
        qsizetype open = -1;
        for (qsizetype i = offset; i < work.size(); ++i) {
            const QChar ch = work.at(i);
            if (ch == QLatin1Char('(') || ch == QLatin1Char('[')) {
                open = i;
                break;
            }
        }
        if (open < 0) {
            break;
        }
        qsizetype close = -1;
        for (qsizetype i = open + 1; i < work.size(); ++i) {
            const QChar ch = work.at(i);
            if (ch == QLatin1Char(')') || ch == QLatin1Char(']')) {
                close = i;
                break;
            }
        }
        if (close < 0) {
            break;
        }
        if (isNoiseSegment(work.mid(open + 1, close - open - 1))) {
            work.remove(open, close - open + 1);
            offset = open;
        } else {
            offset = close + 1;
        }
    }

    // Trailing unbracketed "feat./ft. ..." tail.
    const QString lower = work.toLower();
    const qsizetype n = lower.size();
    for (qsizetype i = 0; i < n; ++i) {
        if (i > 0 && isWordChar(lower.at(i - 1))) {
            continue;
        }
        qsizetype kwLen = 0;
        const QStringView tail(lower.constData() + i, n - i);
        if (tail.startsWith(QLatin1StringView("featuring"))) {
            kwLen = 9;
        } else if (tail.startsWith(QLatin1StringView("feat"))) {
            kwLen = 4;
        } else if (tail.startsWith(QLatin1StringView("ft"))) {
            kwLen = 2;
        }
        if (kwLen == 0) {
            continue;
        }
        qsizetype after = i + kwLen;
        if (after < n && lower.at(after) == QLatin1Char('.')) {
            ++after;
        }
        if (after < n && lower.at(after).isSpace()) {
            work.truncate(i);
            break;
        }
    }

    return work.simplified();
}

} // namespace PlaylistImport
