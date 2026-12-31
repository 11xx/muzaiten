#pragma once

#include "core/Track.h"
#include "reco/TrackScorer.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ArtistRadio {

constexpr int kArtistSeedGenreCap = 4;
constexpr int kArtistSeedAudioGroupCap = 8;

struct AudioCentroid {
    std::vector<float> vector;              // L2-normalized mean of contributing unit vectors; empty on fallback
    std::vector<std::int64_t> contentGroupIds;    // Distinct contributing audio groups in preference order
    std::string primaryPath;                // Highest-ranked contributing track path
};

// Incremental accumulator for an artist's multi-recording CLAP audio centroid.
// Accepts eligible tracks in deterministic preference order, deduplicating by
// audio content group (and song identity when present), unit-normalizing each
// valid compatible vector before averaging, and capping at `maxGroups`.
class AudioCentroidBuilder final {
public:
    explicit AudioCentroidBuilder(int expectedDimension = 0,
                                  int maxGroups = kArtistSeedAudioGroupCap);

    bool isFull() const;
    int groupCount() const { return static_cast<int>(m_contentGroupIds.size()); }
    bool addTrack(const Track &track,
                  std::int64_t contentGroupId,
                  const std::vector<float> &embedding,
                  const std::string &resolvedSongKey = {});
    AudioCentroid finish() const;

private:
    int m_targetDimension = 0;
    int m_maxGroups = kArtistSeedAudioGroupCap;
    std::vector<double> m_sum;
    std::vector<std::int64_t> m_contentGroupIds;
    std::unordered_set<std::int64_t> m_seenGroups;
    std::unordered_set<std::string> m_seenSongKeys;
    std::string m_primaryPath;
};

std::vector<std::string> aggregateSeedGenres(
    const std::vector<std::pair<std::string, int>> &genreCounts,
    const std::unordered_map<std::string, std::string> &aliases,
    const std::unordered_set<std::string> &ignored,
    int cap = kArtistSeedGenreCap);

// The year of the original date, or of the release date when the original one
// holds no readable year. 0 when neither does.
int trackYear(const Track &track);

int medianTrackYear(const std::vector<Track> &tracks);

Track representativeTrack(const std::vector<Track> &tracks,
                          const std::unordered_map<std::string, TrackScorer::Affinity> &affinities);

// Returns eligible local tracks ordered deterministically by rating (explicit
// user ratings break ties among rated tracks), listening affinity, and path.
std::vector<Track> rankedEligibleTracks(
    const std::vector<Track> &tracks,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_set<std::string> &excludedPaths = {});

// Builds an L2-normalized audio centroid from up to `maxGroups` distinct
// eligible analyzed artist audio groups. Invalid, zero-norm, or dimension-
// incompatible embeddings are skipped; an empty centroid signals fallback.
AudioCentroid aggregateAudioCentroid(
    const std::vector<Track> &tracks,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_map<std::string, std::int64_t> &contentGroupsByPath,
    const std::unordered_map<std::int64_t, std::vector<float>> &embeddingsByGroup,
    const std::unordered_set<std::string> &excludedPaths = {},
    const std::unordered_map<std::string, std::string> &resolvedSongKeys = {},
    int expectedDimension = 0,
    int maxGroups = kArtistSeedAudioGroupCap);

TrackScorer::Candidate syntheticSeedCandidate(const std::string &artistName,
                                              const std::vector<std::string> &genresFolded,
                                              int year,
                                              std::int64_t contentGroupId = -1,
                                              std::vector<float> audioCentroid = {});

} // namespace ArtistRadio
