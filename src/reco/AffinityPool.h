#pragma once

#include "reco/TrackScorer.h"

#include <string>
#include <unordered_map>

namespace AffinityPool {

std::unordered_map<std::string, TrackScorer::Affinity> poolBySongKey(
    const std::unordered_map<std::string, TrackScorer::Affinity> &byPath,
    const std::unordered_map<std::string, std::string> &pathToSongKey);

} // namespace AffinityPool
