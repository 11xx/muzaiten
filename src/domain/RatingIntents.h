#pragma once

#include "core/ScanFile.h"

#include <optional>
#include <string>
#include <vector>

namespace muzaiten::domain {

inline constexpr unsigned maxRatingIntentPage = 128;

enum class RatingIntentState {
    Pending, Candidate, BindingConflict, Offline, CaptureRequired, Unsupported, NeedsApply,
    Ineligible, Superseded, Cancelled, Stale
};

struct RatingSelection {
    std::string listener, recording, file;
    std::int64_t version;
    std::optional<int> exactFileRating;
};

struct RatingTargetDecision {
    std::int64_t id;
    std::string file;
    RatingIntentState state;
    bool operator==(const RatingTargetDecision &) const = default;
};

struct RatingIntentStatus {
    RatingTargetDecision target;
    std::optional<std::string> attempt;
};

struct RatingMirrorClaim {
    std::int64_t intent;
    std::string attempt, generation, file, path, evidence;
    std::int64_t version;
    std::uint64_t frontier;
    ScanReadWitness witness;
    std::optional<unsigned> score;
    bool operator==(const RatingMirrorClaim &) const = default;
};

}
