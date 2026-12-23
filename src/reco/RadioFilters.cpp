#include "reco/RadioFilters.h"

namespace RadioFilters {

std::vector<TrackScorer::Candidate> excludeFlaggedCandidates(
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_set<std::string> &flaggedPaths)
{
    if (flaggedPaths.empty()) {
        return candidates;
    }

    std::vector<TrackScorer::Candidate> filtered;
    filtered.reserve(candidates.size());
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (!flaggedPaths.contains(candidate.path)) {
            filtered.push_back(candidate);
        }
    }
    return filtered;
}

std::unordered_map<std::string, TrackScorer::Affinity> excludeFlaggedAffinities(
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_set<std::string> &flaggedPaths)
{
    if (flaggedPaths.empty()) {
        return affinities;
    }

    std::unordered_map<std::string, TrackScorer::Affinity> filtered;
    filtered.reserve(affinities.size());
    for (const auto &[path, affinity] : affinities) {
        if (!flaggedPaths.contains(path)) {
            filtered.emplace(path, affinity);
        }
    }
    return filtered;
}

std::unordered_map<std::string, std::string> excludeFlaggedPathMappings(
    const std::unordered_map<std::string, std::string> &pathToSongKey,
    const std::unordered_set<std::string> &flaggedPaths)
{
    if (flaggedPaths.empty()) {
        return pathToSongKey;
    }

    std::unordered_map<std::string, std::string> filtered;
    filtered.reserve(pathToSongKey.size());
    for (const auto &[path, songKey] : pathToSongKey) {
        if (!flaggedPaths.contains(path)) {
            filtered.emplace(path, songKey);
        }
    }
    return filtered;
}

} // namespace RadioFilters
