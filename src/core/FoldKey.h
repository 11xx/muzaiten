#pragma once

#include <QChar>
#include <QSet>
#include <QString>
#include <QStringList>

#include <array>

// Lightweight grouping key: whitespace-normalized + case-folded. Shared by the
// scrobbler backfill match index and the radio recommender so artist/album
// identity folds identically everywhere (deliberately distinct from the search
// engine's heavier CJK-aware Fold, which is tuned for recall, not equality).
namespace FoldKey {

// Case-fold + collapse whitespace for a single field.
inline QString fold(const QString &value)
{
    return value.simplified().toCaseFolded();
}

// Composite "albumartist\nalbum" key; the newline separator can never occur in a
// simplified field, so distinct pairs never collide.
inline QString albumKey(const QString &albumArtist, const QString &album)
{
    return fold(albumArtist) + QLatin1Char('\n') + fold(album);
}

inline QString songKey(const QString &mbRecordingId, const QString &artist, const QString &title)
{
    if (!mbRecordingId.isEmpty()) {
        return QStringLiteral("mbid:") + mbRecordingId;
    }
    return QStringLiteral("at:") + fold(artist) + QLatin1Char('\n') + fold(title);
}

inline QString albumGroupKey(const QString &releaseGroupMbid, const QString &albumArtist,
                             const QString &album)
{
    if (!releaseGroupMbid.isEmpty()) {
        return QStringLiteral("rg:") + releaseGroupMbid;
    }
    return albumKey(albumArtist, album);
}

// Splits a multi-artist credit into individual case-folded artist tokens on
// semicolons and featured-artist connectors ("feat.", "ft.", "featuring",
// "with") while preserving single-artist band names containing "&" or ",".
inline QStringList artistTokens(const QString &artistName)
{
    const QString folded = fold(artistName);
    if (folded.isEmpty()) {
        return {};
    }

    QStringList tokens;
    const auto addToken = [&tokens](QString part) {
        part = part.trimmed();
        while (!part.isEmpty() && (part.front() == u'(' || part.front() == u'[')) {
            part.remove(0, 1);
            part = part.trimmed();
        }
        while (!part.isEmpty() && (part.back() == u')' || part.back() == u']')) {
            part.chop(1);
            part = part.trimmed();
        }
        if (!part.isEmpty() && !tokens.contains(part)) {
            tokens.push_back(part);
        }
    };

    const auto splitOnConnectors = [&](const QString &segment) {
        static constexpr std::array<QLatin1StringView, 6> kConnectors{{
            QLatin1StringView(" featuring "),
            QLatin1StringView(" feat. "),
            QLatin1StringView(" feat "),
            QLatin1StringView(" ft. "),
            QLatin1StringView(" ft "),
            QLatin1StringView(" with "),
        }};
        // Normalize parenthesized "(feat. X)" / "[ft. X]" into space-delimited connectors.
        QString normalized = segment;
        normalized.replace(QLatin1StringView(" (feat. "), QLatin1StringView(" feat. "));
        normalized.replace(QLatin1StringView(" (feat "), QLatin1StringView(" feat "));
        normalized.replace(QLatin1StringView(" (ft. "), QLatin1StringView(" ft. "));
        normalized.replace(QLatin1StringView(" (ft "), QLatin1StringView(" ft "));
        normalized.replace(QLatin1StringView(" (featuring "), QLatin1StringView(" featuring "));
        normalized.replace(QLatin1StringView(" [feat. "), QLatin1StringView(" feat. "));
        normalized.replace(QLatin1StringView(" [ft. "), QLatin1StringView(" ft. "));

        QStringList pending{normalized};
        for (const QLatin1StringView conn : kConnectors) {
            QStringList next;
            for (const QString &item : pending) {
                qsizetype start = 0;
                for (;;) {
                    const qsizetype pos = item.indexOf(conn, start);
                    if (pos < 0) {
                        next.push_back(item.mid(start));
                        break;
                    }
                    next.push_back(item.mid(start, pos - start));
                    start = pos + conn.size();
                }
            }
            pending = std::move(next);
        }
        for (const QString &part : pending) {
            addToken(part);
        }
    };

    const QStringList semiParts = folded.split(u';', Qt::SkipEmptyParts);
    for (const QString &segment : semiParts) {
        splitOnConnectors(segment);
    }
    return tokens;
}

// True when any folded artist token of `artistOrFolded` matches an entry in
// `recentTokens` (which may contain either full folded names or tokens).
inline bool artistsOverlap(const QString &artistOrFolded, const QSet<QString> &recentTokens)
{
    if (artistOrFolded.isEmpty() || recentTokens.isEmpty()) {
        return false;
    }
    const QString folded = fold(artistOrFolded);
    if (recentTokens.contains(folded)) {
        return true;
    }
    const QStringList tokens = artistTokens(folded);
    for (const QString &token : tokens) {
        if (recentTokens.contains(token)) {
            return true;
        }
    }
    return false;
}

} // namespace FoldKey
