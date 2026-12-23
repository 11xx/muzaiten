#pragma once

#include "reco/TrackScorer.h"

#include <string>
#include <vector>

namespace ReasonText {

std::string sentence(const std::vector<TrackScorer::Component> &components);
std::string breakdown(const std::vector<TrackScorer::Component> &components);

} // namespace ReasonText
