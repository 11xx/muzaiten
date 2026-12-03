#pragma once

#include "domain/SourceIndex.h"

#include <array>
#include <map>
#include <set>

class ServiceRoutingTable;

namespace muzaiten::domain { class CoreStore; }

namespace muzaiten::runtime {

struct OccurrenceSource {
    std::string id;
    std::optional<std::string> connection, target;
    bool operator==(const OccurrenceSource &) const = default;
};

struct SourceOccurrence {
    std::string id, recording;
    std::optional<OccurrenceSource> original;
    std::optional<std::string> pinnedRelease;
};

struct ListingRoute {
    std::string connection, service;
    // An eligible route for a private listing requires a grant for that
    // exact listing and connection. The host supplies the observed instance.
    bool accountMatched = false;
    std::optional<std::string> listingInstance;
    std::string extensionId = {};
};

struct ListingAvailability {
    // The host's eligible route when the occurrence specifies no connection.
    std::optional<ListingRoute> preferred;
    // Active and entitled routes only, keyed by their connection.
    std::map<std::string, ListingRoute, std::less<>> bound;
};

struct SourceAvailability {
    std::set<std::string, std::less<>> localFiles;
    std::set<std::string, std::less<>> unavailableLocalFiles;
    std::map<std::string, ListingAvailability, std::less<>> listings;
};

struct SourcePreferences {
    bool preferLocal = false;
    // Lower positions rank first. Unranked services follow ranked services.
    std::map<std::string, std::size_t, std::less<>> serviceRanks;
};

enum class SourceReason { Original, PreferLocal, LocalAlternative, ServiceAlternative, Unavailable };

struct SourceDecision {
    std::string occurrence;
    std::optional<OccurrenceSource> original;
    SourceReason reason = SourceReason::Unavailable;
    std::shared_ptr<const domain::IndexedSource> actual;
    std::optional<std::string> connection;
    std::size_t binding = 0;
    std::optional<std::string> extensionId = {};
};

// A window contains the current occurrence and up to two upcoming ones.
using SourceWindow = std::array<std::optional<SourceOccurrence>, 3>;
using SourceDecisions = std::array<std::optional<SourceDecision>, 3>;

SourceAvailability populateServiceAvailability(
    const std::shared_ptr<const domain::SourceIndex> &index,
    const SourceWindow &window,
    const ServiceRoutingTable &routing,
    SourceAvailability base = {},
    const domain::CoreStore *core = nullptr);

SourceDecisions decideSources(const std::shared_ptr<const domain::SourceIndex> &index, const SourceWindow &window,
    const SourceAvailability &availability, const SourcePreferences &preferences);

}
