#include "scanner/PathMetadataGuesser.h"

#include <QStringList>

#include <array>
#include <filesystem>
#include <string>

// Heuristics adapted from Web Scrobbler / Metadata Filter (MIT). See the header.
namespace {

// First-separator split (Web Scrobbler `defaultSeparators` + `splitString`).
// Ordered so multi-char separators win over their single-char prefixes.
const QStringList &separators()
{
    static const QStringList kSeparators = {
        QStringLiteral(" – "),  // spaced en dash
        QStringLiteral(" — "),  // spaced em dash
        QStringLiteral(" - "),
        QStringLiteral(" ~ "),
        QStringLiteral(" // "),
        QStringLiteral(" | "),
        QStringLiteral(" · "),  // spaced middle dot
        QStringLiteral("–"),
        QStringLiteral("—"),
        QStringLiteral(" / "),
    };
    return kSeparators;
}

// {left, right} split on the first separator found, or {whole, ""} if none.
QPair<QString, QString> splitOnFirstSeparator(const QString &text)
{
    qsizetype bestIndex = -1;
    qsizetype bestLength = 0;
    for (const QString &sep : separators()) {
        const qsizetype index = text.indexOf(sep);
        if (index >= 0 && (bestIndex < 0 || index < bestIndex)) {
            bestIndex = index;
            bestLength = sep.size();
        }
    }
    if (bestIndex < 0) {
        return {text, QString()};
    }
    return {text.left(bestIndex), text.mid(bestIndex + bestLength)};
}

bool isAsciiDigit(QChar c) noexcept
{
    return c.unicode() >= '0' && c.unicode() <= '9';
}

bool isWordChar(QChar c) noexcept
{
    return c.isLetterOrNumber() || c == QLatin1Char('_');
}

bool isYear4(QStringView s) noexcept
{
    return s.size() == 4
        && ((s.at(0) == QLatin1Char('1') && s.at(1) == QLatin1Char('9'))
            || (s.at(0) == QLatin1Char('2') && s.at(1) == QLatin1Char('0')))
        && isAsciiDigit(s.at(2)) && isAsciiDigit(s.at(3));
}

bool isTechnicalBracketContent(QStringView content)
{
    static const std::array<QLatin1StringView, 14> kTokens = {
        QLatin1StringView("flac"),    QLatin1StringView("mp3"),
        QLatin1StringView("mqa"),     QLatin1StringView("dsd"),
        QLatin1StringView("sacd"),    QLatin1StringView("cd"),
        QLatin1StringView("dvd"),     QLatin1StringView("blu-ray"),
        QLatin1StringView("bit"),     QLatin1StringView("khz"),
        QLatin1StringView("hz"),      QLatin1StringView("eac"),
        QLatin1StringView("vinyl"),   QLatin1StringView("lp"),
    };
    const QString lower = content.toString().toLower();
    const qsizetype n = lower.size();

    // Check word-bounded technical tokens.
    for (qsizetype i = 0; i < n; ++i) {
        if (i > 0 && isWordChar(lower.at(i - 1))) {
            continue;
        }
        const QStringView tail(lower.constData() + i, n - i);
        for (const auto &tok : kTokens) {
            if (tail.startsWith(tok)) {
                const qsizetype end = i + tok.size();
                if (end == n || !isWordChar(lower.at(end))) {
                    return true;
                }
            }
        }
    }

    // Check \d+\s*(?:bit|kHz|Hz)
    for (qsizetype i = 0; i < n; ++i) {
        if (!isAsciiDigit(lower.at(i))) {
            continue;
        }
        qsizetype j = i;
        while (j < n && isAsciiDigit(lower.at(j))) {
            ++j;
        }
        while (j < n && lower.at(j).isSpace()) {
            ++j;
        }
        const QStringView tail(lower.constData() + j, n - j);
        if (tail.startsWith(QLatin1StringView("bit"))
            || tail.startsWith(QLatin1StringView("khz"))
            || tail.startsWith(QLatin1StringView("hz"))) {
            return true;
        }
    }
    return false;
}

void removeEmptyBrackets(QString &text)
{
    qsizetype i = 0;
    while (i < text.size()) {
        const QChar open = text.at(i);
        if (open == QLatin1Char('(') || open == QLatin1Char('[')) {
            const QChar expectedClose = (open == QLatin1Char('(')) ? QLatin1Char(')') : QLatin1Char(']');
            qsizetype j = i + 1;
            while (j < text.size() && text.at(j).isSpace()) {
                ++j;
            }
            if (j < text.size() && text.at(j) == expectedClose) {
                text.remove(i, j - i + 1);
                continue;
            }
        }
        ++i;
    }
}

void removeLeadingYearBracket(QString &text)
{
    const qsizetype n = text.size();
    qsizetype pos = 0;
    while (pos < n && text.at(pos).isSpace()) {
        ++pos;
    }
    if (pos >= n || (text.at(pos) != QLatin1Char('[') && text.at(pos) != QLatin1Char('('))) {
        return;
    }
    ++pos;
    while (pos < n && text.at(pos).isSpace()) {
        ++pos;
    }
    if (pos + 4 > n || !isYear4(QStringView(text.constData() + pos, 4))) {
        return;
    }
    pos += 4;
    while (pos < n && text.at(pos).isSpace()) {
        ++pos;
    }
    if (pos >= n || (text.at(pos) != QLatin1Char(']') && text.at(pos) != QLatin1Char(')'))) {
        return;
    }
    ++pos;
    while (pos < n && text.at(pos).isSpace()) {
        ++pos;
    }
    text.remove(0, pos);
}

void removeTechnicalBrackets(QString &text)
{
    qsizetype offset = 0;
    while (offset < text.size()) {
        qsizetype open = -1;
        for (qsizetype i = offset; i < text.size(); ++i) {
            const QChar c = text.at(i);
            if (c == QLatin1Char('[') || c == QLatin1Char('(')) {
                open = i;
                break;
            }
        }
        if (open < 0) {
            break;
        }
        qsizetype close = -1;
        for (qsizetype i = open + 1; i < text.size(); ++i) {
            const QChar c = text.at(i);
            if (c == QLatin1Char(']') || c == QLatin1Char(')')) {
                close = i;
                break;
            }
        }
        if (close < 0) {
            break;
        }
        if (isTechnicalBracketContent(QStringView(text.constData() + open + 1, close - open - 1))) {
            qsizetype start = open;
            while (start > 0 && text.at(start - 1).isSpace()) {
                --start;
            }
            text.remove(start, close - start + 1);
            offset = start;
        } else {
            offset = close + 1;
        }
    }
}

void collapseWhitespace(QString &text)
{
    QString out;
    out.reserve(text.size());
    bool inSpace = false;
    for (const QChar c : text) {
        if (c.isSpace()) {
            if (!inSpace) {
                out.append(QLatin1Char(' '));
                inSpace = true;
            }
        } else {
            out.append(c);
            inSpace = false;
        }
    }
    text = std::move(out);
}

// Tidy a guessed field: underscores -> spaces, drop empty brackets, collapse runs
// of whitespace, and trim leading/trailing junk symbols (Metadata Filter's
// TRIM_SYMBOLS rules).
QString clean(QString text)
{
    text.replace(QLatin1Char('_'), QLatin1Char(' '));
    removeEmptyBrackets(text);
    removeLeadingYearBracket(text);
    removeTechnicalBrackets(text);
    collapseWhitespace(text);

    const auto isJunk = [](QChar c, bool allowAt) {
        return c.isSpace() || c == QLatin1Char('/') || c == QLatin1Char(',')
            || c == QLatin1Char(':') || c == QLatin1Char(';') || c == QLatin1Char('~')
            || c == QLatin1Char('"') || c == QLatin1Char('-')
            || (allowAt && c == QLatin1Char('@'));
    };
    qsizetype start = 0;
    while (start < text.size() && isJunk(text.at(start), true)) {
        ++start;
    }
    qsizetype end = text.size();
    while (end > start && isJunk(text.at(end - 1), false)) {
        --end;
    }
    return text.mid(start, end - start).trimmed();
}

// Strip a leading track number ("01 - ", "01.", "1)", "07 ") and return it.
// Only a 1-2 digit run followed by a plain space is taken, so a title like
// "100 Years" is not mistaken for a track number; any digit run followed by an
// explicit separator (-._)]) is taken.
int takeLeadingTrackNumber(QString &text)
{
    const qsizetype n = text.size();
    qsizetype pos = 0;
    while (pos < n && text.at(pos).isSpace()) {
        ++pos;
    }
    const qsizetype digitStart = pos;
    while (pos < n && isAsciiDigit(text.at(pos))) {
        ++pos;
    }
    const qsizetype digitLen = pos - digitStart;
    if (digitLen == 0) {
        return 0;
    }

    // Try withSeparator: ^\s*(\d{1,3})\s*[-._)\]]+\s*
    if (digitLen <= 3) {
        qsizetype p = pos;
        while (p < n && text.at(p).isSpace()) {
            ++p;
        }
        const auto isSep = [](QChar c) {
            return c == QLatin1Char('-') || c == QLatin1Char('.')
                || c == QLatin1Char('_') || c == QLatin1Char(')') || c == QLatin1Char(']');
        };
        const qsizetype sepStart = p;
        while (p < n && isSep(text.at(p))) {
            ++p;
        }
        if (p > sepStart) {
            while (p < n && text.at(p).isSpace()) {
                ++p;
            }
            const int number = QStringView(text.constData() + digitStart, digitLen).toInt();
            text = text.mid(p);
            return number;
        }
    }

    // Try withSpace: ^\s*(\d{1,2})\s+(?=\D)
    if (digitLen <= 2) {
        qsizetype p = pos;
        while (p < n && text.at(p).isSpace()) {
            ++p;
        }
        if (p > pos && p < n && !isAsciiDigit(text.at(p))) {
            const int number = QStringView(text.constData() + digitStart, digitLen).toInt();
            text = text.mid(p);
            return number;
        }
    }

    return 0;
}

QString withoutTrailingYear(QString text)
{
    qsizetype end = text.size();
    while (end > 0 && text.at(end - 1).isSpace()) {
        --end;
    }
    if (end > 0 && (text.at(end - 1) == QLatin1Char(')') || text.at(end - 1) == QLatin1Char(']'))) {
        --end;
    }
    if (end >= 5 && isYear4(QStringView(text.constData() + end - 4, 4))) {
        qsizetype pos = end - 4;
        if (pos > 0 && (text.at(pos - 1) == QLatin1Char('(') || text.at(pos - 1) == QLatin1Char('['))) {
            --pos;
        }
        const qsizetype wsEnd = pos;
        while (pos > 0 && text.at(pos - 1).isSpace()) {
            --pos;
        }
        if (pos < wsEnd) {
            text.truncate(pos);
        }
    }
    return clean(text);
}

QString relativePathUnderRoot(const QString &libraryRoot, const QString &filePath)
{
    if (libraryRoot.isEmpty()) {
        return filePath;
    }
    const QByteArray rootBytes = libraryRoot.toUtf8();
    const QByteArray fileBytes = filePath.toUtf8();
    const std::filesystem::path rootFs = std::filesystem::path(
        std::string(rootBytes.constData(), static_cast<std::size_t>(rootBytes.size()))).lexically_normal();
    const std::filesystem::path fileFs = std::filesystem::path(
        std::string(fileBytes.constData(), static_cast<std::size_t>(fileBytes.size()))).lexically_normal();
    if (rootFs.is_absolute() != fileFs.is_absolute()) {
        return filePath;
    }
    const std::string rel = fileFs.lexically_relative(rootFs).string();
    if (rel.empty() || rel == "." || rel == ".." || rel.starts_with("../")) {
        return filePath;
    }
    return QString::fromUtf8(rel.data(), static_cast<qsizetype>(rel.size()));
}

bool isLikelyUtilityDirectory(const QString &name)
{
    const QString normalized = clean(name).toLower();
    if (normalized.isEmpty()) {
        return true;
    }
    static const QStringList utilityNames = {
        QStringLiteral("covers"),
        QStringLiteral("cover"),
        QStringLiteral("artwork"),
        QStringLiteral("art"),
        QStringLiteral("booklet"),
        QStringLiteral("booklets"),
        QStringLiteral("scans"),
        QStringLiteral("scan"),
        QStringLiteral("images"),
        QStringLiteral("image"),
    };
    for (const QString &utility : utilityNames) {
        if (normalized == utility || normalized.startsWith(utility + QLatin1Char(' '))) {
            return true;
        }
    }
    return false;
}

} // namespace

namespace PathMetadataGuesser {

GuessedMetadata guess(const QString &filePath, const QString &libraryRoot)
{
    GuessedMetadata guessed;

    // Directory components between the library root and the file decide how many
    // levels are Artist/Album. Fall back to the file's own parent dirs when the
    // path is not under the root (e.g. resolved through a link root).
    QString relative = relativePathUnderRoot(libraryRoot, filePath);
    QStringList parts = relative.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return guessed;
    }
    const QString fileName = parts.takeLast();  // parts now holds only directories
    const QStringList &dirs = parts;

    if (dirs.size() >= 2) {
        const QString rawArtist = dirs.at(dirs.size() - 2);
        const QString rawAlbum = dirs.at(dirs.size() - 1);
        if (!isLikelyUtilityDirectory(rawAlbum)) {
            guessed.artist = clean(rawArtist);
            guessed.album = clean(rawAlbum);

            const QPair<QString, QString> albumSplit = splitOnFirstSeparator(rawAlbum);
            if (!albumSplit.second.isEmpty()) {
                const QString splitArtist = withoutTrailingYear(albumSplit.first);
                const QString splitAlbum = clean(albumSplit.second);
                if (!splitAlbum.isEmpty()
                    && (guessed.artist.isEmpty()
                        || splitArtist.compare(guessed.artist, Qt::CaseInsensitive) == 0
                        || rawArtist.startsWith(QLatin1Char('@'))
                        || guessed.artist.contains(QStringLiteral("collection"), Qt::CaseInsensitive))) {
                    guessed.artist = splitArtist.isEmpty() ? guessed.artist : splitArtist;
                    guessed.album = splitAlbum;
                }
            }
        }
    } else if (dirs.size() == 1) {
        // A single containing folder is most useful as the artist (the artist
        // panel groups first); the album fills in from the real tags later.
        if (!isLikelyUtilityDirectory(dirs.at(0))) {
            guessed.artist = clean(dirs.at(0));
        }
    }

    const qsizetype dot = fileName.lastIndexOf(QLatin1Char('.'));
    QString base = dot >= 0 ? fileName.left(dot) : fileName;
    guessed.trackNumber = takeLeadingTrackNumber(base);

    if (guessed.artist.isEmpty()) {
        // Flat layout: try to read "Artist - Title" out of the filename itself.
        const QPair<QString, QString> split = splitOnFirstSeparator(base);
        if (!split.second.isEmpty()) {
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
