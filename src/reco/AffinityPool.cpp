#include "reco/AffinityPool.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

void addAffinity(TrackScorer::Affinity &pooled, const TrackScorer::Affinity &affinity)
{
    pooled.playEvents += affinity.playEvents;
    pooled.finished += affinity.finished;
    pooled.skipped += affinity.skipped;
    pooled.listenCount += affinity.listenCount;
    pooled.lastPlayedAtSecs = std::max(pooled.lastPlayedAtSecs, affinity.lastPlayedAtSecs);
    pooled.baselineMax = std::max(pooled.baselineMax, affinity.baselineMax);
}

} // namespace

namespace AffinityPool {

std::unordered_map<std::string, TrackScorer::Affinity> poolBySongKey(
    const std::unordered_map<std::string, TrackScorer::Affinity> &byPath,
    const std::unordered_map<std::string, std::string> &pathToSongKey)
{
    std::unordered_map<std::string, TrackScorer::Affinity> pooledByPath = byPath;
    if (byPath.empty() || pathToSongKey.empty()) {
        return pooledByPath;
    }

    std::unordered_map<std::string, std::vector<std::string>> pathsBySongKey;
    pathsBySongKey.reserve(pathToSongKey.size());
    for (const auto &[path, songKey] : pathToSongKey) {
        if (!songKey.empty()) {
            pathsBySongKey[songKey].push_back(path);
        }
    }

    std::unordered_map<std::string, TrackScorer::Affinity> pooledBySongKey;
    for (const auto &[path, affinity] : byPath) {
        const auto it = pathToSongKey.find(path);
        if (it == pathToSongKey.end() || it->second.empty()) {
            continue;
        }
        addAffinity(pooledBySongKey[it->second], affinity);
    }

    for (const auto &[songKey, pooled] : pooledBySongKey) {
        const auto it = pathsBySongKey.find(songKey);
        if (it == pathsBySongKey.end()) {
            continue;
        }
        for (const std::string &path : it->second) {
            pooledByPath[path] = pooled;
        }
    }
    return pooledByPath;
}

} // namespace AffinityPool
