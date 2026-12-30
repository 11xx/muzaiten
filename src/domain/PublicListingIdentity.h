#pragma once

#include "domain/CoreGraph.h"

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::domain::detail {

inline constexpr std::string_view publicListingIdentityRule = "org.muzaiten.public-listing-identity/1";

struct PublicListingPair {
    std::string listingId;
    std::string canonicalListing;
    std::string recordingId;
    std::string canonicalRecording;
    std::vector<std::string> listingOfLinks;
};

enum class PublicPairLookupStatus {
    None,
    Unique,
    Ambiguous,
};

struct PublicPairLookup {
    PublicPairLookupStatus status = PublicPairLookupStatus::None;
    std::optional<PublicListingPair> pair;
};

// Inspects a single held public listing and its live installation-trusted
// listing-of links to verify whether it proves a unique, unconflicted held
// recording pair on the exact delivering coordinate.
PublicPairLookup inspectHeldPublicListing(const Database &db, std::string_view listingId,
    std::string_view expectedService, std::string_view expectedKey, GraphBudget &budget);

// Resolves a unique held public listing + recording pair for an exact
// registered (service, key) delivering coordinate. Returns None if no proven
// pair exists, Unique if exactly one canonical public pair exists, or Ambiguous
// when duplicate public listings or conflicting listing-of targets exist.
PublicPairLookup findUniquePublicListingPair(const Database &db, std::string_view service,
    std::string_view key, GraphBudget &budget, const std::set<std::string> &excludeListings = {});

// Returns true if automatic same-as linking between idA and idB is blocked by a
// standing negative (rejected), disputed, conflicted, retracted, or candidate
// head on the pair or across their canonical alias groups. A caller that can
// resolve its own candidate passes rejectCandidate=false.
bool sameAsPairBlockedByStandingState(const Database &db, std::string_view idA,
    std::string_view idB, GraphBudget &budget, bool rejectCandidate = true);

}
