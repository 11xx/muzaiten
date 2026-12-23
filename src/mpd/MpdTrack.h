#pragma once

#include <cstdint>
#include <string>

struct MpdTrack {
    struct MusicBrainz {
        std::string artistId;
        std::string albumArtistId;
        std::string releaseId;
        std::string releaseGroupId;
        std::string recordingId;
        std::string trackId;
        std::string workId;
    };

    std::string uri;
    std::string title;
    std::string artistName;
    std::string albumArtistName;
    std::string albumTitle;
    int trackNumber = 0;
    int discNumber = 0;
    std::int64_t durationMs = 0;
    std::string date;
    MusicBrainz musicBrainz;
};
