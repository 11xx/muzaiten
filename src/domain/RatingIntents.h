#pragma once

#include "core/ScanFile.h"

#include <QByteArray>

#include <optional>
#include <string>
#include <vector>

namespace muzaiten::domain {

inline constexpr unsigned maxRatingIntentPage = 128;

enum class RatingIntentState {
    Pending, Candidate, BindingConflict, Offline, CaptureRequired, Unsupported, NeedsApply,
    Ineligible, Superseded, Cancelled, Stale, Matching, Published, Failed, Blocked, ExternalConflict
};

struct RatingSelection {
    std::string listener, recording, file;
    std::int64_t version;
    std::optional<int> exactFileRating;
    std::optional<ScanReadWitness> selectedSource = {};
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

struct RatingReviewRow {
    RatingTargetDecision target;
    std::optional<std::string> attempt;
    std::string path, recording, edit;
    std::optional<int> intended, observed;
    std::optional<std::int64_t> version;
    bool observedMissing = false;
    QString title, observation;
};

struct RatingJournalEntry {
    std::int64_t intent;
    std::string attempt;
    QByteArray manifest;
};

struct RatingMirrorClaim {
    std::int64_t intent;
    std::string attempt, generation, file, path, evidence;
    std::int64_t version;
    std::uint64_t frontier;
    ScanReadWitness witness;
    std::optional<unsigned> score;
    std::optional<std::string> capturedContent = {};
    bool operator==(const RatingMirrorClaim &) const = default;
};

}
