#pragma once

#include "core/Track.h"
#include "extensions/ExtensionCatalogue.h"

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class ServiceRoutingTable;

namespace ExtensionCatalogue {
[[nodiscard]] std::optional<Track> projectTrackFromItem(
    const std::string &extensionId,
    const std::string &connectionId,
    const ServiceRoutingTable *routing,
    const Item &item,
    bool requireDeliverable = true);
}

namespace ExtensionCatalogue::Wire {
inline constexpr std::size_t maxNavigations = 32;
inline constexpr std::size_t maxPending = 8;
inline constexpr int deadlineMs = 8000;
inline constexpr std::size_t cursorBytes = 512;

struct Request {
    std::string method;
    muzaiten::native::Json params = muzaiten::native::Json::object();
};
std::optional<CatalogueInvocation> invocation(const muzaiten::native::Json &value);
bool validActionInput(const CatalogueInvocation &form, const muzaiten::native::Json &input);

std::optional<Request> encode(const Query &query, const ExtensionConnectionRef &connection);

struct Decoded {
    std::variant<Page, Item> content;
    std::string next;
    std::size_t retainedBytes = 0;
    Presentation presentation;
    std::vector<Item> detailItems;
    std::optional<int> detailTotalCount;
    bool detailDynamic = false;
    std::string collectionKind = "unknown";
    std::string ordering;
};
std::optional<Decoded> decode(const muzaiten::native::Json &response, const Query &query);

// Only accepted pages advance this state. Forked cursors inherit the same prefix.
struct Pagination {
    struct Member {
        Reference ref;
        std::string occurrenceKey;
        bool operator==(const Member &) const = default;
    };
    static constexpr std::size_t maxRows = 5000;
    std::unordered_set<std::string> cursors;
    std::unordered_map<std::string, Reference> occurrences;
    std::size_t rows = 0;
    std::optional<int> total;
    std::string collectionKind = "unknown";
    std::string ordering;
    // Only Queue continuations need the source sequence independent of Queue edits.
    std::optional<std::vector<Member>> queuePrefix;
    void forkQueue(const std::vector<Item> &items);
    void seedQueue(const muzaiten::native::Json &items, const ExtensionServiceItem &playable);
    bool canRestart() const;
    std::string accept(Decoded &page);
};

struct QueueReplay {
    static constexpr int maxPages = 256;
    Pagination fresh;
    enum class Step { Reject, More, Deliver };
    Step advance(const Pagination &source, Decoded &page);
};
} // namespace ExtensionCatalogue::Wire
