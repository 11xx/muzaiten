#pragma once

#include "domain/CoreTypes.h"

#include <map>

namespace muzaiten::domain {

enum class BindingState { Unbound, Bound, Ambiguous };
enum class BindingBasis { Witness, Link };
enum class BindingReason { NoClaim, WitnessWithheld, WitnessRejected, ConflictedLink };

struct RecordingBinding {
    BindingState state = BindingState::Unbound;
    std::optional<std::string> recording;
    std::vector<std::string> targets; // canonical IDs, sorted
};

struct ListenBinding {
    RecordingBinding entry, component;
    std::optional<BindingBasis> basis;
    std::optional<BindingReason> reason;
    std::vector<std::string> members;
};

struct CountSelection {
    std::string_view listener;
    // Absent selects all histories of the canonical listener. An empty span selects none.
    std::optional<std::span<const std::string>> histories;
    std::string_view policy = "none";
    AssertionTrust trust;
};

struct RecordingBuckets {
    std::uint64_t counted = 0, merged = 0, ambiguousBinding = 0;
    std::uint64_t unqualified = 0, unknownQualification = 0;
};

struct CountBuckets : RecordingBuckets {
    std::uint64_t outOfScope = 0, exclusionConflict = 0, excluded = 0;
    std::uint64_t boundElsewhere = 0, unbound = 0;
};

enum class CountInertReason { Negative, Conflicted, UnknownScope, CrossListener, Contradicted };

struct CountInertLink {
    LinkKey key;
    CountInertReason reason;
    auto operator<=>(const CountInertLink &) const = default;
};

struct ListenCount {
    std::uint64_t universe = 0;
    CountBuckets buckets;
    std::map<std::string, std::uint64_t> mergedByRule;
    std::uint64_t candidateEdges = 0, candidateComponents = 0;
    std::vector<CountInertLink> inertLinks;
    std::vector<std::string> ignoredHistories;
};

struct RecordingCount {
    std::string recording;
    RecordingBuckets buckets;
};

struct RecordingCounts {
    std::uint64_t universe = 0;
    std::vector<RecordingCount> recordings;
};

}
