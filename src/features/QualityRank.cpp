#include "features/QualityRank.h"

#include "core/Track.h"
#include "native/Utf8.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace {

int codecBase(std::string_view codec)
{
    const std::string c = muzaiten::native::toLowerAscii(codec);
    if (isDsdCodec(c)) {
        return 120000;
    }
    if (c == "flac" || c == "alac" || c == "wav"
        || c == "aiff" || c == "aif" || c == "ape"
        || c == "wv" || c == "tak" || c == "tta"
        || c == "shn") {
        return 60000;
    }
    if (c == "opus" || c == "aac" || c == "m4a"
        || c == "ogg" || c == "vorbis") {
        return 30000;
    }
    if (c == "mp3") {
        return 20000;
    }
    return 10000;
}

} // namespace

namespace QualityRank {

bool isVinylTagged(const std::vector<std::string> &mediaTags)
{
    for (const std::string &tag : mediaTags) {
        if (muzaiten::native::toLowerAscii(tag).find("vinyl") != std::string::npos) {
            return true;
        }
    }
    return false;
}

int score(const Copy &copy)
{
    int value = codecBase(copy.codec);
    value += std::max(0, copy.bitDepth) * 1000;
    value += std::max(0, copy.sampleRateHz) / 100;
    value += std::max(0, copy.bitrateKbps);
    if (isVinylTagged(copy.mediaTags)) {
        value -= 50000;
    }
    return value;
}

std::string bestPath(const std::vector<Copy> &copies, const std::string &pinnedPath)
{
    if (!pinnedPath.empty()) {
        for (const Copy &copy : copies) {
            if (copy.path == pinnedPath) {
                return pinnedPath;
            }
        }
    }

    std::string best;
    int bestScore = 0;
    bool haveBest = false;
    for (const Copy &copy : copies) {
        if (copy.path.empty()) {
            continue;
        }
        const int copyScore = score(copy);
        if (!haveBest || copyScore > bestScore || (copyScore == bestScore && copy.path < best)) {
            haveBest = true;
            bestScore = copyScore;
            best = copy.path;
        }
    }
    return best;
}

} // namespace QualityRank
