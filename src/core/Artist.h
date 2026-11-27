#pragma once

#include <QString>

enum class BrowseGroupMode {
    AlbumArtist,
    AlbumArtistCombined,
    TrackArtist,
    Genre,
    Year,
    Composer,
};

inline QString browseGroupModeKey(BrowseGroupMode mode)
{
    switch (mode) {
    case BrowseGroupMode::AlbumArtist: return QStringLiteral("album_artist");
    case BrowseGroupMode::AlbumArtistCombined: return QStringLiteral("album_artist_combined");
    case BrowseGroupMode::TrackArtist: return QStringLiteral("track_artist");
    case BrowseGroupMode::Genre: return QStringLiteral("genre");
    case BrowseGroupMode::Year: return QStringLiteral("year");
    case BrowseGroupMode::Composer: return QStringLiteral("composer");
    }
    return QStringLiteral("album_artist");
}

inline BrowseGroupMode browseGroupModeFromKey(const QString &key)
{
    if (key == QLatin1String("album_artist_combined")) return BrowseGroupMode::AlbumArtistCombined;
    if (key == QLatin1String("track_artist")) return BrowseGroupMode::TrackArtist;
    if (key == QLatin1String("genre")) return BrowseGroupMode::Genre;
    if (key == QLatin1String("year")) return BrowseGroupMode::Year;
    if (key == QLatin1String("composer")) return BrowseGroupMode::Composer;
    return BrowseGroupMode::AlbumArtist;
}

inline QString browseGroupModeLabel(BrowseGroupMode mode)
{
    switch (mode) {
    case BrowseGroupMode::AlbumArtist: return QStringLiteral("Album artist");
    case BrowseGroupMode::AlbumArtistCombined: return QStringLiteral("Album artist (full credit)");
    case BrowseGroupMode::TrackArtist: return QStringLiteral("Track artist");
    case BrowseGroupMode::Genre: return QStringLiteral("Genre");
    case BrowseGroupMode::Year: return QStringLiteral("Year");
    case BrowseGroupMode::Composer: return QStringLiteral("Composer");
    }
    return QStringLiteral("Album artist");
}

inline bool isArtistBrowseGroupMode(BrowseGroupMode mode)
{
    return mode == BrowseGroupMode::AlbumArtist
        || mode == BrowseGroupMode::AlbumArtistCombined
        || mode == BrowseGroupMode::TrackArtist;
}

struct Artist {
    qint64 id = 0;
    QString name;
    QString sortName;
    int albumCount = 0;
    QString browseId = {};
    QString browseDetail = {};

    QString selectionKey() const { return browseId.isEmpty() ? name : browseId; }
};

