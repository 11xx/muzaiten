#include "reco/GenreCuration.h"

#include "core/GenreTags.h"
#include "db/Database.h"
#include "native/Utf8.h"
#include "reco/SelectedRadioLibrary.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

bool hasNonAsciiLetter(std::string_view s)
{
    std::size_t pos = 0;
    while (pos < s.size()) {
        char32_t cp = 0;
        pos += muzaiten::native::decodeUtf8(s, pos, cp);
        if (cp > 127 && muzaiten::native::isUnicodeLetter(cp)) {
            return true;
        }
    }
    return false;
}

// Letters of every script count, including combining marks. Leaving them out
// would reduce names such as "k-pop 한국" to their ASCII part.
std::string punctuationFoldKey(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    while (pos < s.size()) {
        char32_t cp = 0;
        pos += muzaiten::native::decodeUtf8(s, pos, cp);
        if (muzaiten::native::isUnicodeLetterOrNumber(cp) || muzaiten::native::isUnicodeNonSpacingMark(cp)
            || muzaiten::native::isUnicodeSpacingCombiningMark(cp)) {
            muzaiten::native::appendUtf8(out, cp);
        }
    }
    return out;
}

bool looksLikeClassifierToken(std::string_view genre)
{
    const std::size_t colon = genre.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    const std::string_view prefix = genre.substr(0, colon);
    const std::string_view suffix = genre.substr(colon + 1);

    // Matches \d+_information:.*
    constexpr std::string_view kInfoSuffix = "_information";
    if (prefix.size() > kInfoSuffix.size() && prefix.ends_with(kInfoSuffix)) {
        const std::string_view digits = prefix.substr(0, prefix.size() - kInfoSuffix.size());
        bool allDigits = !digits.empty();
        for (const char c : digits) {
            if (!(c >= '0' && c <= '9')) {
                allDigits = false;
                break;
            }
        }
        if (allDigits) {
            return true;
        }
    }

    // Matches [a-z0-9_.-]{1,32}:[^\s].* (which also covers [a-z]{1,4}:[^\s].*)
    if (prefix.size() <= 32 && !suffix.empty()) {
        char32_t firstSuffixCp = 0;
        (void)muzaiten::native::decodeUtf8(suffix, 0, firstSuffixCp);
        if (!muzaiten::native::isUnicodeSpace(firstSuffixCp)) {
            for (const char c : prefix) {
                const bool ok = (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9')
                    || c == '_' || c == '.' || c == '-';
                if (!ok) {
                    return false;
                }
            }
            return true;
        }
    }
    return false;
}

int compareCaseInsensitive(std::string_view a, std::string_view b)
{
    const std::string la = muzaiten::native::toLowerUnicode(a);
    const std::string lb = muzaiten::native::toLowerUnicode(b);
    return la.compare(lb);
}

} // namespace

namespace GenreCuration {

AliasValidation validateAlias(const std::string &alias, const std::string &canonical)
{
    AliasValidation result;
    result.aliasFolded = GenreTags::folded(alias);
    result.canonicalFolded = GenreTags::folded(canonical);
    if (result.aliasFolded.empty()) {
        result.error = "Genre alias needs a non-empty alias";
    } else if (result.canonicalFolded.empty()) {
        result.error = "Genre alias needs a non-empty canonical genre";
    } else if (result.aliasFolded == result.canonicalFolded) {
        result.error = "Genre alias must point at a different canonical genre";
    }
    return result;
}

muzaiten::domain::GenreSettings legacySettings(const Database &db)
{
    muzaiten::domain::GenreSettings out;
    out.aliases = db.genreAliases();
    out.ignored = db.ignoredRadioGenres();
    return out;
}

std::string editLegacySettings(Database &db, const muzaiten::domain::GenreSettingsEdit &edit, std::string &error)
{
    using namespace muzaiten::domain;
    if (const auto *alias = std::get_if<EditGenreAlias>(&edit)) {
        if ((!alias->previousAlias.empty() && alias->previousAlias != alias->alias
                && !db.removeGenreAlias(alias->previousAlias))
            || !(alias->canonical ? db.setGenreAlias(alias->alias, *alias->canonical)
                                  : db.removeGenreAlias(alias->alias))) {
            error = db.lastError();
            return {};
        }
        return alias->alias;
    }
    const auto &change = std::get<EditIgnoredRadioGenre>(edit);
    const std::string folded = GenreTags::folded(change.genre);
    const auto settings = legacySettings(db);
    const std::string canonical = change.resolveAlias ? GenreTags::canonical(folded, settings.aliases) : folded;
    if (!db.setRadioGenreIgnored(canonical, change.ignored)) {
        error = db.lastError();
        return {};
    }
    return canonical;
}

namespace {

std::vector<ReportRow> report(
    const muzaiten::domain::GenreSettings &settings,
    const std::unordered_map<std::string, int> &counts,
    int total,
    const std::function<std::vector<std::string>(const std::string &)> &sampleArtists)
{
    const auto &[aliases, ignored] = settings;
    std::unordered_map<std::string, int> canonicalDf;
    for (const auto &[genre, count] : counts) {
        const std::string canonical = GenreTags::canonical(genre, aliases);
        if (canonical.empty() || GenreTags::isNonGenre(canonical)) {
            continue;
        }
        canonicalDf[canonical] += count;
    }

    std::unordered_map<std::string, std::vector<std::string>> nearDupGroups;
    for (const auto &[genre, count] : counts) {
        const std::string key = punctuationFoldKey(genre);
        if (!key.empty()) {
            nearDupGroups[key].push_back(genre);
        }
    }
    for (auto &[key, group] : nearDupGroups) {
        std::sort(group.begin(), group.end(), [](const std::string &a, const std::string &b) {
            return compareCaseInsensitive(a, b) < 0;
        });
    }

    std::vector<ReportRow> rows;
    rows.reserve(counts.size());
    for (const auto &[genre, count] : counts) {
        ReportRow row;
        row.genre = genre;
        row.df = count;
        row.canonical = GenreTags::canonical(row.genre, aliases);
        const bool stoplisted = GenreTags::isNonGenre(row.canonical);
        if (ignored.contains(row.canonical)) {
            row.status = "ignored";
        } else if (stoplisted) {
            row.status = "stoplist";
        } else if (row.canonical != row.genre) {
            row.status = "alias";
        } else {
            row.status = "ok";
        }

        int dfForIdf = row.df;
        if (!stoplisted) {
            if (const auto it = canonicalDf.find(row.canonical); it != canonicalDf.end()) {
                dfForIdf = it->second;
            }
        }
        row.idf = std::log(std::max(2.0, static_cast<double>(total) / std::max(1, dfForIdf)));
        row.sampleArtists = sampleArtists(row.genre);

        const std::string key = punctuationFoldKey(row.genre);
        if (const auto it = nearDupGroups.find(key); it != nearDupGroups.end() && it->second.size() > 1) {
            for (const std::string &other : it->second) {
                if (other != row.genre) {
                    row.flags.push_back("neardup:" + other);
                    break;
                }
            }
        }
        if (hasNonAsciiLetter(row.genre)) {
            row.flags.push_back("nonascii");
        }
        if (row.genre.find('|') != std::string::npos || row.genre.find(';') != std::string::npos
            || row.genre.find('/') != std::string::npos) {
            row.flags.push_back("separator");
        }
        if (looksLikeClassifierToken(row.genre)) {
            row.flags.push_back("classifier");
        }

        rows.push_back(std::move(row));
    }

    std::sort(rows.begin(), rows.end(), [](const ReportRow &a, const ReportRow &b) {
        if (a.df != b.df) {
            return a.df > b.df;
        }
        return compareCaseInsensitive(a.genre, b.genre) < 0;
    });
    return rows;
}

} // namespace

std::vector<ReportRow> buildReportRows(Database &db, int *taggedTrackTotal)
{
    int total = 0;
    const auto counts = db.genreTrackCounts(&total);
    if (taggedTrackTotal) *taggedTrackTotal = total;
    return report(legacySettings(db), counts, total, [&db](const std::string &genre) {
        return db.sampleArtistsForGenre(genre, 3);
    });
}

muzaiten::domain::CoreResult<std::vector<ReportRow>> buildReportRows(
    const muzaiten::domain::CoreStore &core,
    const Database &library,
    const muzaiten::domain::GenreSettings &settings,
    int *taggedTrackTotal)
{
    const auto files = SelectedRadioLibrary::read(core, library);
    if (!files) return std::unexpected(files.error());
    int total = 0;
    std::unordered_map<std::string, int> counts;
    std::unordered_map<std::string, std::unordered_set<std::string>> artists;
    for (const auto &[path, file] : *files) {
        const std::unordered_set<std::string> genres(file.foldedGenres.begin(), file.foldedGenres.end());
        if (!genres.empty()) ++total;
        for (const auto &genre : genres) {
            ++counts[genre];
            if (!file.track.artistName.empty()) artists[genre].insert(file.track.artistName);
        }
    }
    if (taggedTrackTotal) *taggedTrackTotal = total;
    return report(settings, counts, total, [&](const std::string &genre) {
        std::vector<std::string> sample;
        if (const auto it = artists.find(genre); it != artists.end()) {
            sample.assign(it->second.begin(), it->second.end());
        }
        std::ranges::sort(sample, [](const std::string &left, const std::string &right) {
            const int order = compareCaseInsensitive(left, right);
            return order != 0 ? order < 0 : left < right;
        });
        if (sample.size() > 3) {
            sample.resize(3);
        }
        return sample;
    });
}

} // namespace GenreCuration
