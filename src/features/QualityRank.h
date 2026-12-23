#pragma once

#include <string>
#include <vector>

namespace QualityRank {

struct Copy {
    std::string path;
    std::string codec;
    int bitDepth = 0;
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    std::vector<std::string> mediaTags;
};

bool isVinylTagged(const std::vector<std::string> &mediaTags);
int score(const Copy &copy);
std::string bestPath(const std::vector<Copy> &copies, const std::string &pinnedPath = {});

} // namespace QualityRank
