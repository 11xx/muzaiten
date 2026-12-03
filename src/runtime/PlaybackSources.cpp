#include "runtime/PlaybackSources.h"

#include "extensions/ServiceRouting.h"

#include <algorithm>
#include <limits>

namespace muzaiten::runtime {
namespace {

using namespace domain;

std::optional<std::size_t> matchingBinding(const IndexedSource &source, const SourceOccurrence &occurrence,
    const std::optional<std::string> &target)
{
    for (std::size_t i = 0; i < source.accepted.bindings.size(); ++i) {
        if (target && source.accepted.bindings[i].target != *target) continue;
        if (occurrence.pinnedRelease && source.accepted.bindings[i].release != occurrence.pinnedRelease) continue;
        return i;
    }
    return {};
}

const ListingRoute *eligibleRoute(const IndexedSource &source, const ListingSourceAddress &address,
    const SourceAvailability &availability, const std::optional<std::string> &connection)
{
    const auto found = availability.listings.find(source.accepted.id);
    if (found == availability.listings.end()) return nullptr;
    const auto &routes = found->second;
    const auto *route = routes.preferred ? &*routes.preferred : nullptr;
    if (connection) {
        const auto bound = routes.bound.find(*connection);
        route = bound != routes.bound.end() && bound->second.connection == *connection ? &bound->second : nullptr;
    }
    if (!route || route->service != address.service) return nullptr;
    if (address.accountScoped) {
        if ((!route->extensionOwned && route->connection.empty()) || !route->accountMatched
            || (address.instance && route->listingInstance != address.instance))
            return nullptr;
    } else if (route->connection.empty() && route->extensionId.empty()) {
        return nullptr;
    }
    return route;
}

struct Choice {
    const IndexedSource *source = nullptr;
    const ListingRoute *route = nullptr;
    std::size_t binding = 0;
    std::size_t rank = std::numeric_limits<std::size_t>::max();
};

Choice eligible(const SourceIndex &index, const IndexedSource &source, const SourceOccurrence &occurrence,
    const SourceAvailability &availability, const SourcePreferences &preferences, const OccurrenceSource *original)
{
    const auto binding = matchingBinding(source, occurrence, original ? original->target : std::nullopt);
    if (!binding) return {};
    if (const auto *local = std::get_if<LocalSourceAddress>(&source.address)) {
        const bool present = local->managedPresent ? *local->managedPresent : availability.localFiles.contains(source.accepted.id);
        if ((!original || !original->connection) && present && index.rootAvailable(local->scanRoot)
            && !availability.unavailableLocalFiles.contains(source.accepted.id))
            return {&source, nullptr, *binding};
        return {};
    }
    const auto &address = std::get<ListingSourceAddress>(source.address);
    const auto *route = eligibleRoute(source, address, availability, original ? original->connection : std::nullopt);
    if (!route) return {};
    const auto rank = preferences.serviceRanks.find(address.service);
    return {&source, route, *binding,
        rank == preferences.serviceRanks.end() ? std::numeric_limits<std::size_t>::max() : rank->second};
}

SourceDecision decide(const std::shared_ptr<const SourceIndex> &index, const SourceOccurrence &occurrence,
    const SourceAvailability &availability, const SourcePreferences &preferences)
{
    SourceDecision result{occurrence.id, occurrence.original, SourceReason::Unavailable, {}, {}, 0};
    const auto group = index ? index->find(occurrence.recording) : nullptr;
    if (!group) return result;
    const auto select = [&](const Choice &choice, SourceReason reason) {
        result.reason = reason;
        result.actual = std::shared_ptr<const IndexedSource>(index, choice.source);
        result.binding = choice.binding;
        if (choice.route) {
            if (!choice.route->connection.empty()) result.connection = choice.route->connection;
            if (!choice.route->extensionId.empty()) result.extensionId = choice.route->extensionId;
        }
    };

    Choice original;
    if (occurrence.original) {
        const auto &bound = *occurrence.original;
        const auto source = std::ranges::lower_bound(group->sources, bound.id, {},
            [](const IndexedSource &item) -> const std::string & { return item.accepted.id; });
        if (source != group->sources.end() && source->accepted.id == bound.id)
            original = eligible(*index, *source, occurrence, availability, preferences, &bound);
        if (original.source && (!preferences.preferLocal || !original.route)) {
            select(original, SourceReason::Original);
            return result;
        }
    }

    Choice service;
    for (const auto &source : group->sources) {
        const bool local = source.accepted.kind == RecordingSourceKind::File;
        if (original.source && !local) continue;
        // An occurrence bound to a connection cannot move its original
        // listing to another account. Other accepted listings can substitute.
        if (occurrence.original && occurrence.original->connection
            && occurrence.original->id == source.accepted.id) continue;
        const auto alternative = eligible(*index, source, occurrence, availability, preferences, nullptr);
        if (!alternative.source) continue;
        if (local) {
            select(alternative, original.source ? SourceReason::PreferLocal : SourceReason::LocalAlternative);
            return result;
        }
        if (!service.source || alternative.rank < service.rank) service = alternative;
    }

    if (original.source) select(original, SourceReason::Original);
    else if (service.source) select(service, SourceReason::ServiceAlternative);
    return result;
}

}

SourceAvailability populateServiceAvailability(
    const std::shared_ptr<const domain::SourceIndex> &index,
    const SourceWindow &window,
    const ServiceRoutingTable &routing,
    SourceAvailability base)
{
    // Listing grants belong to the current routing and ownership snapshots.
    // A caller can reuse local file evidence across those snapshots.
    base.listings.clear();
    if (!index) return base;
    for (const auto &slot : window) {
        if (!slot) continue;
        const auto group = index->find(slot->recording);
        if (!group) continue;
        for (const auto &source : group->sources) {
            const auto *address = std::get_if<domain::ListingSourceAddress>(&source.address);
            if (!address) continue;
            if (base.listings.contains(source.accepted.id)) continue;

            const QString service = QString::fromStdString(address->service);
            const QString key = QString::fromStdString(address->key);
            if (!address->accountScoped) {
                const auto routed = routing.routePublicListing(service, key);
                if (routed.status != ServiceRouteResult::Status::Routed) continue;
                const auto ext = routing.extension(routed.extensionId);
                ListingRoute route;
                route.service = address->service;
                route.extensionId = routed.extensionId.toStdString();
                if (ext && !ext->activeConnectionId.isEmpty())
                    route.connection = ext->activeConnectionId.toStdString();
                auto &entry = base.listings[source.accepted.id];
                entry.preferred = route;
                if (!route.connection.empty())
                    entry.bound.emplace(route.connection, route);
            } else {
                if (!address->ownerRead) continue;
                const auto &owner = address->owner;
                const QString ownerExt = owner ? QString::fromStdString(owner->extension) : QString{};
                const QString ownerAccount = owner ? QString::fromStdString(owner->account) : QString{};
                const QString instance = address->instance ? QString::fromStdString(*address->instance) : QString{};
                const auto routed = routing.routeAccountListing(service, key, ownerExt, ownerAccount, instance);
                const bool isLegacyMedia = (ownerAccount == QLatin1String("media")
                    || (ownerExt.isEmpty() && ownerAccount.isEmpty()))
                    && (instance.isEmpty() || instance == service + QLatin1String("/media/recording/recording"));
                const bool extensionOwned = (ownerAccount == ExtensionCatalogue::extensionOwnerAccountToken || isLegacyMedia)
                    && routed.connectionId.isEmpty();
                if (routed.status != ServiceRouteResult::Status::Routed
                    || (routed.connectionId.isEmpty() && !extensionOwned)) continue;
                ListingRoute route;
                route.connection = routed.connectionId.toStdString();
                route.service = address->service;
                route.accountMatched = true;
                route.extensionOwned = extensionOwned;
                route.listingInstance = address->instance;
                route.extensionId = routed.extensionId.toStdString();
                auto &entry = base.listings[source.accepted.id];
                entry.preferred = route;
                if (!route.connection.empty())
                    entry.bound.emplace(route.connection, route);
            }
        }
    }
    return base;
}

SourceDecisions decideSources(const std::shared_ptr<const domain::SourceIndex> &index, const SourceWindow &window,
    const SourceAvailability &availability, const SourcePreferences &preferences)
{
    SourceDecisions decisions;
    for (std::size_t slot = 0; slot < window.size(); ++slot)
        if (window[slot]) decisions[slot] = decide(index, *window[slot], availability, preferences);
    return decisions;
}

}
