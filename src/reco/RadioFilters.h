#pragma once

#include "reco/TrackScorer.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace RadioFilters {

std::vector<TrackScorer::Candidate> excludeFlaggedCandidates(
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_set<std::string> &flaggedPaths);

std::unordered_map<std::string, TrackScorer::Affinity> excludeFlaggedAffinities(
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_set<std::string> &flaggedPaths);

std::unordered_map<std::string, std::string> excludeFlaggedPathMappings(
    const std::unordered_map<std::string, std::string> &pathToSongKey,
    const std::unordered_set<std::string> &flaggedPaths);

} // namespace RadioFilters
