#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace SongIdentity {

struct TrackIdentity {
    std::string path;
    std::string artist;
    std::string title;
    std::string mbRecordingId;
    std::int64_t contentGroupId = -1;
    std::string canonicalRecording = {};
};

// Builds path -> resolved song key. Content groups are strongest, MBID equality
// is next, and artist/title fallback only merges rows that lack an MBID, so a
// closed FeatureStore preserves the FoldKey::songKey-only behavior.
std::unordered_map<std::string, std::string> resolvedSongKeys(const std::vector<TrackIdentity> &tracks);

// Returns the transitive identity component containing targetPath. This is the
// narrow counterpart to resolvedSongKeys: callers may supply only rows reached
// by walking group, MBID, and fallback-key indexes instead of the whole library.
std::vector<std::string> pathsConnectedToTrack(const std::vector<TrackIdentity> &tracks, const std::string &targetPath);

} // namespace SongIdentity
