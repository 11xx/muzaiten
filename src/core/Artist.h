#pragma once

#include <cstdint>
#include <string>
#include <string_view>

enum class BrowseGroupMode {
    AlbumArtist,
    AlbumArtistCombined,
    TrackArtist,
    Genre,
    Year,
    Composer,
};

inline std::string browseGroupModeKey(BrowseGroupMode mode)
{
    switch (mode) {
    case BrowseGroupMode::AlbumArtist: return "album_artist";
    case BrowseGroupMode::AlbumArtistCombined: return "album_artist_combined";
    case BrowseGroupMode::TrackArtist: return "track_artist";
    case BrowseGroupMode::Genre: return "genre";
    case BrowseGroupMode::Year: return "year";
    case BrowseGroupMode::Composer: return "composer";
    }
    return "album_artist";
}

inline BrowseGroupMode browseGroupModeFromKey(std::string_view key)
{
    if (key == "album_artist_combined") return BrowseGroupMode::AlbumArtistCombined;
    if (key == "track_artist") return BrowseGroupMode::TrackArtist;
    if (key == "genre") return BrowseGroupMode::Genre;
    if (key == "year") return BrowseGroupMode::Year;
    if (key == "composer") return BrowseGroupMode::Composer;
    return BrowseGroupMode::AlbumArtist;
}

inline std::string browseGroupModeLabel(BrowseGroupMode mode)
{
    switch (mode) {
    case BrowseGroupMode::AlbumArtist: return "Album artist";
    case BrowseGroupMode::AlbumArtistCombined: return "Album artist (full credit)";
    case BrowseGroupMode::TrackArtist: return "Track artist";
    case BrowseGroupMode::Genre: return "Genre";
    case BrowseGroupMode::Year: return "Year";
    case BrowseGroupMode::Composer: return "Composer";
    }
    return "Album artist";
}

inline bool isArtistBrowseGroupMode(BrowseGroupMode mode)
{
    return mode == BrowseGroupMode::AlbumArtist
        || mode == BrowseGroupMode::AlbumArtistCombined
        || mode == BrowseGroupMode::TrackArtist;
}

struct Artist {
    std::int64_t id = 0;
    std::string name;
    std::string sortName;
    int albumCount = 0;
    std::string browseId = {};
    std::string browseDetail = {};

    std::string selectionKey() const { return browseId.empty() ? name : browseId; }
};
