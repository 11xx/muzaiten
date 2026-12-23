#pragma once

#include "reco/TrackScorer.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace RadioMix {

enum class Mode {
    Rediscovery,
    DeepCuts,
};

std::optional<Mode> modeFromString(std::string_view mode);

std::vector<TrackScorer::Candidate> filterCandidates(
    Mode mode,
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    std::int64_t nowSecs);

bool isRediscoveryCandidate(const TrackScorer::Candidate &candidate,
                            const TrackScorer::Affinity &affinity,
                            std::int64_t nowSecs,
                            int minimumAgeDays);

bool isDeepCutCandidate(const TrackScorer::Candidate &candidate,
                        const std::unordered_map<std::string, bool> &likedArtists,
                        const std::unordered_map<std::string, TrackScorer::Affinity> &affinities);

} // namespace RadioMix
