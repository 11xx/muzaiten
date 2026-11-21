#pragma once

#include "domain/CoreStore.h"

namespace muzaiten::domain::binding {

inline constexpr std::string_view recordingMbidRule = "org.muzaiten.recording-mbid-bucket/1";
inline constexpr std::size_t maxBucketEntries = maxCoreViewPage;

struct CopyWitness {
    std::string file, recording, evidence;
    auto operator<=>(const CopyWitness &) const = default;
};

struct HumanDecision {
    std::string revision, destination;
    auto operator<=>(const HumanDecision &) const = default;
};

// The caller supplies current placement witnesses and the per-bucket ownership
// and human decision coordinates. Core checks the records at its read cut.
struct RecordingBucket {
    std::string_view key;
    std::span<const CopyWitness> copies;
    std::span<const std::string> owned;
    std::span<const HumanDecision> human;
    bool complete = false;
    bool enabled = false;
    bool approved = false;
    std::size_t changeLimit = 0;
    bool verifiedOwnership = false;
};

enum class Reason {
    MalformedKey, CompetingDestinations, NoQualifiedDestination, MissingDuration,
    IncompatibleDuration, StandingNegative, Unapproved, Disabled, Incomplete,
    UnverifiedObservation, AmbiguousKey, ContradictedDuration, UnverifiedDecision, ConflictingDecision, ChangeLimit
};

std::string_view reasonName(Reason reason);

enum class CopyState { Member, OtherKey, NoKey, Malformed, Ambiguous, Unverified };

struct Duration {
    std::optional<std::uint64_t> milliseconds;
    std::string basis;
    std::vector<std::string> conflicts;
};

struct CopyRead {
    CopyWitness witness;
    CopyState state;
    Duration duration;
};

struct Decision {
    std::string revision;
    LinkKey key;
    auto operator<=>(const Decision &) const = default;
};

struct Destination {
    std::string recording;
    std::vector<std::string> component;
    Duration duration;
    std::vector<Decision> authority, human;
    std::vector<std::string> authorityEvidence;
};

struct DeferredWithdrawal {
    LinkKey key;
    std::vector<std::string> owned, otherAcceptances;
};

struct RecordingPreview {
    std::uint64_t frontier;
    std::vector<std::string> members;
    std::vector<CopyRead> copies;
    std::vector<Destination> destinations;
    std::vector<Decision> owned, independent, objections;
    std::vector<std::string> objectionEvidence;
    std::vector<Reason> reasons;
    std::vector<LinkKey> additions;
    std::vector<Decision> retractions;
    std::vector<DeferredWithdrawal> deferredWithdrawals;
    std::size_t changeCount = 0;
};

}
