#pragma once

#include "mpd/MpdTrack.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

namespace MpdCatalogue {

inline constexpr std::size_t batchRows = 512;
inline constexpr std::size_t batchBytes = 1024 * 1024;

struct Stage {
    std::string batch;
    std::vector<MpdTrack> tracks;
};

struct Publish {
    std::string batch;
    std::string source;
    std::string musicDirectory;
    std::string configPath;
};

struct Prune {};

using Step = std::variant<Stage, Publish, Prune>;

inline auto fields(const MpdTrack &track)
{
    return std::tie(track.uri, track.title, track.artistName, track.albumArtistName, track.albumTitle,
        track.trackNumber, track.discNumber, track.durationMs, track.date, track.musicBrainz.artistId,
        track.musicBrainz.albumArtistId, track.musicBrainz.releaseId, track.musicBrainz.recordingId,
        track.musicBrainz.trackId);
}

inline std::size_t fieldBytes(const std::string &value) { return value.size(); }
inline std::size_t fieldBytes(std::int64_t) { return sizeof(std::int64_t); }
inline std::size_t fieldBytes(int) { return sizeof(std::int64_t); }

inline std::size_t bytes(const MpdTrack &track)
{
    return std::apply([](const auto &...field) { return (fieldBytes(field) + ...); }, fields(track));
}

}
