#include "reco/GenreCuration.h"

#include "core/GenreTags.h"
#include "db/Database.h"
#include "reco/SelectedRadioLibrary.h"

#include <QHash>
#include <QSet>

#include <algorithm>
#include <cmath>

namespace {

bool hasNonAsciiLetter(const QString &s)
{
    for (const QChar c : s) {
        if (c.isLetter() && c.unicode() > 127) {
            return true;
        }
    }
    return false;
}

QString punctuationFoldKey(const QString &s)
{
    QString out;
    out.reserve(s.size());
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        if ((u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9')) {
            out.append(c);
        }
    }
    return out;
}

bool looksLikeClassifierToken(const QString &genre)
{
    const qsizetype colon = genre.indexOf(u':');
    if (colon <= 0) {
        return false;
    }
    const QStringView prefix = QStringView(genre).left(colon);
    const QStringView suffix = QStringView(genre).mid(colon + 1);

    // Matches \d+_information:.*
    constexpr QStringView kInfoSuffix = u"_information";
    if (prefix.size() > kInfoSuffix.size() && prefix.endsWith(kInfoSuffix)) {
        const QStringView digits = prefix.left(prefix.size() - kInfoSuffix.size());
        bool allDigits = !digits.isEmpty();
        for (const QChar c : digits) {
            if (!(c >= u'0' && c <= u'9')) {
                allDigits = false;
                break;
            }
        }
        if (allDigits) {
            return true;
        }
    }

    // Matches [a-z0-9_.-]{1,32}:[^\s].* (which also covers [a-z]{1,4}:[^\s].*)
    if (prefix.size() <= 32 && !suffix.isEmpty() && !suffix.front().isSpace()) {
        for (const QChar c : prefix) {
            const char16_t u = c.unicode();
            const bool ok = (u >= u'a' && u <= u'z')
                || (u >= u'0' && u <= u'9')
                || u == u'_' || u == u'.' || u == u'-';
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    return false;
}

} // namespace

namespace GenreCuration {

AliasValidation validateAlias(const QString &alias, const QString &canonical)
{
    AliasValidation result;
    result.aliasFolded = QString::fromStdString(GenreTags::folded(alias.toStdString()));
    result.canonicalFolded = QString::fromStdString(GenreTags::folded(canonical.toStdString()));
    if (result.aliasFolded.isEmpty()) {
        result.error = QStringLiteral("Genre alias needs a non-empty alias");
    } else if (result.canonicalFolded.isEmpty()) {
        result.error = QStringLiteral("Genre alias needs a non-empty canonical genre");
    } else if (result.aliasFolded == result.canonicalFolded) {
        result.error = QStringLiteral("Genre alias must point at a different canonical genre");
    }
    return result;
}

muzaiten::domain::GenreSettings legacySettings(const Database &db)
{
    muzaiten::domain::GenreSettings out;
    const auto qAliases = db.genreAliases();
    out.aliases.reserve(static_cast<std::size_t>(qAliases.size()));
    for (auto it = qAliases.cbegin(); it != qAliases.cend(); ++it) {
        out.aliases.emplace(it.key().toStdString(), it.value().toStdString());
    }
    const auto qIgnored = db.ignoredRadioGenres();
    out.ignored.reserve(static_cast<std::size_t>(qIgnored.size()));
    for (const auto &g : qIgnored) {
        out.ignored.insert(g.toStdString());
    }
    return out;
}

QString editLegacySettings(Database &db, const muzaiten::domain::GenreSettingsEdit &edit, QString &error)
{
    using namespace muzaiten::domain;
    if (const auto *alias = std::get_if<EditGenreAlias>(&edit)) {
        const QString aliasQ = QString::fromStdString(alias->alias);
        if ((!alias->previousAlias.empty() && alias->previousAlias != alias->alias
                && !db.removeGenreAlias(QString::fromStdString(alias->previousAlias)))
            || !(alias->canonical ? db.setGenreAlias(aliasQ, QString::fromStdString(*alias->canonical))
                                  : db.removeGenreAlias(aliasQ))) {
            error = db.lastError();
            return {};
        }
        return aliasQ;
    }
    const auto &change = std::get<EditIgnoredRadioGenre>(edit);
    const std::string folded = GenreTags::folded(change.genre);
    const auto settings = legacySettings(db);
    const std::string canonicalStd = change.resolveAlias ? GenreTags::canonical(folded, settings.aliases) : folded;
    const QString canonical = QString::fromStdString(canonicalStd);
    if (!db.setRadioGenreIgnored(canonical, change.ignored)) {
        error = db.lastError();
        return {};
    }
    return canonical;
}

namespace {

QVector<ReportRow> report(const muzaiten::domain::GenreSettings &settings, const QHash<QString, int> &counts, int total,
    const std::function<QStringList(const QString &)> &sampleArtists)
{
    const auto &[aliases, ignored] = settings;
    QHash<QString, int> canonicalDf;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        const std::string canonicalStd = GenreTags::canonical(it.key().toStdString(), aliases);
        const QString canonical = QString::fromStdString(canonicalStd);
        if (canonical.isEmpty() || GenreTags::isNonGenre(canonicalStd)) {
            continue;
        }
        canonicalDf[canonical] += it.value();
    }

    QHash<QString, QStringList> nearDupGroups;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        const QString key = punctuationFoldKey(it.key());
        if (!key.isEmpty()) {
            nearDupGroups[key].append(it.key());
        }
    }
    for (QStringList &group : nearDupGroups) {
        group.sort(Qt::CaseInsensitive);
    }

    QVector<ReportRow> rows;
    rows.reserve(counts.size());
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        ReportRow row;
        row.genre = it.key();
        row.df = it.value();
        const std::string canonicalStd = GenreTags::canonical(row.genre.toStdString(), aliases);
        row.canonical = QString::fromStdString(canonicalStd);
        const bool stoplisted = GenreTags::isNonGenre(canonicalStd);
        if (ignored.contains(canonicalStd)) {
            row.status = QStringLiteral("ignored");
        } else if (stoplisted) {
            row.status = QStringLiteral("stoplist");
        } else if (row.canonical != row.genre) {
            row.status = QStringLiteral("alias");
        } else {
            row.status = QStringLiteral("ok");
        }

        const int dfForIdf = stoplisted ? row.df : canonicalDf.value(row.canonical, row.df);
        row.idf = std::log(std::max(2.0, static_cast<double>(total) / std::max(1, dfForIdf)));
        row.sampleArtists = sampleArtists(row.genre);

        const QString key = punctuationFoldKey(row.genre);
        const QStringList nearDups = nearDupGroups.value(key);
        if (nearDups.size() > 1) {
            for (const QString &other : nearDups) {
                if (other != row.genre) {
                    row.flags.append(QStringLiteral("neardup:%1").arg(other));
                    break;
                }
            }
        }
        if (hasNonAsciiLetter(row.genre)) {
            row.flags.append(QStringLiteral("nonascii"));
        }
        if (row.genre.contains(QLatin1Char('|')) || row.genre.contains(QLatin1Char(';'))
            || row.genre.contains(QLatin1Char('/'))) {
            row.flags.append(QStringLiteral("separator"));
        }
        if (looksLikeClassifierToken(row.genre)) {
            row.flags.append(QStringLiteral("classifier"));
        }

        rows.append(std::move(row));
    }

    std::sort(rows.begin(), rows.end(), [](const ReportRow &a, const ReportRow &b) {
        if (a.df != b.df) {
            return a.df > b.df;
        }
        return QString::compare(a.genre, b.genre, Qt::CaseInsensitive) < 0;
    });
    return rows;
}

}

QVector<ReportRow> buildReportRows(Database &db, int *taggedTrackTotal)
{
    int total = 0;
    const auto counts = db.genreTrackCounts(&total);
    if (taggedTrackTotal) *taggedTrackTotal = total;
    return report(legacySettings(db), counts, total, [&db](const QString &genre) {
        return db.sampleArtistsForGenre(genre, 3);
    });
}

muzaiten::domain::CoreResult<QVector<ReportRow>> buildReportRows(const muzaiten::domain::CoreStore &core,
    const Database &library, const muzaiten::domain::GenreSettings &settings, int *taggedTrackTotal)
{
    const auto files = SelectedRadioLibrary::read(core, library);
    if (!files) return std::unexpected(files.error());
    int total = 0;
    QHash<QString, int> counts;
    QHash<QString, QSet<QString>> artists;
    for (const auto &file : *files) {
        const QSet<QString> genres(file.foldedGenres.begin(), file.foldedGenres.end());
        if (!genres.isEmpty()) ++total;
        for (const auto &genre : genres) {
            ++counts[genre];
            if (!file.track.artistName.isEmpty()) artists[genre].insert(file.track.artistName);
        }
    }
    if (taggedTrackTotal) *taggedTrackTotal = total;
    return report(settings, counts, total, [&](const QString &genre) {
        auto sample = artists.value(genre).values();
        std::ranges::sort(sample, [](const QString &left, const QString &right) {
            const int order = left.compare(right, Qt::CaseInsensitive);
            return order ? order < 0 : left < right;
        });
        return sample.mid(0, 3);
    });
}

} // namespace GenreCuration
