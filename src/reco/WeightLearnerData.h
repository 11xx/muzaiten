#pragma once

#include "app/StoreFile.h"
#include "reco/WeightLearner.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native { class SqliteDb; }
namespace muzaiten::domain { class HistoryStore; }

namespace WeightLearnerData {

// A pick joins the first radio play event, or else the first unheard queue
// removal, of the same track within this many seconds after the pick.
inline constexpr int kJoinWindowSecs = 12 * 60 * 60;

// Label weight of a pick removed from the queue unheard: a rejection, but
// with less evidence than a skip of a track that actually started playing.
inline constexpr double kRemovalWeight = 0.5;

struct LoadResult {
    std::vector<WeightLearner::Sample> samples;
    std::string error;
    int playSamples = 0;       // picks joined to a play event
    int removalSamples = 0;    // picks joined to an unheard queue removal
    int skippedInvalidWeights = 0;
    int skippedNoSignals = 0;
};

// What a play says about its pick: true for an early skip, false for a play
// that finished or lasted as long as a counted listen. Empty when it ended
// sooner for another reason, such as a stop, a closed player or another song
// chosen by hand.
std::optional<bool> rejectedPick(std::string_view outcome, std::int64_t playedMs, std::int64_t durationMs);
bool isEarlySkip(std::string_view outcome, std::int64_t playedMs, std::int64_t durationMs);
LoadResult loadSamples(const muzaiten::native::SqliteDb &history);
LoadResult loadSamples(const muzaiten::domain::HistoryStore &history);
LoadResult loadSamplesFromFile(const StoreFile &file);

} // namespace WeightLearnerData
