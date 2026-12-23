#pragma once

#include <string>

struct MusicBrainzIds {
    std::string artistId;
    std::string albumArtistId;
    std::string releaseId;
    std::string releaseGroupId;
    std::string recordingId;
    std::string trackId;
    std::string workId;

    bool operator==(const MusicBrainzIds &) const = default;
};
