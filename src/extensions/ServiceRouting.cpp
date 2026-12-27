#include "extensions/ServiceRouting.h"

#include "core/Track.h"
#include "musicdata/ReaderRules.h"
#include "native/Utf8.h"

#include <algorithm>
#include <unordered_set>

namespace {

bool containsString(const std::vector<std::string> &list, std::string_view value)
{
    return std::ranges::find(list, value) != list.end();
}

std::optional<std::pair<std::string, std::string>> parseAccountInstance(std::string_view instance)
{
    const auto parts = muzaiten::native::split(instance, '/', /*keepEmpty=*/true);
    if (parts.size() < 3 || parts[0].empty() || parts[1].empty())
        return std::nullopt;
    return std::pair{std::string(parts[0]), std::string(parts[1])};
}

} // namespace

std::vector<std::string> ExtensionRouteEntry::eligibleAccounts() const
{
    std::unordered_set<std::string> accounts;
    if (!connectedAccountIds.empty()) {
        for (const std::string &acct : connectedAccountIds) {
            if (!acct.empty()) accounts.insert(acct);
        }
        if (!activeAccountId.empty()) accounts.insert(activeAccountId);
    } else {
        if (!activeAccountId.empty()) accounts.insert(activeAccountId);
        for (const auto &[conn, acct] : accountPinsByConnection) {
            if (!acct.empty()) accounts.insert(acct);
        }
        if (accounts.empty() && !activeConnectionId.empty())
            accounts.insert(activeConnectionId);
    }
    std::vector<std::string> out(accounts.begin(), accounts.end());
    std::ranges::sort(out);
    return out;
}

std::optional<ExtensionServiceItem> ExtensionRouteEntry::serviceItemFor(std::string_view subjectKind) const
{
    for (const auto &entry : serviceItems) {
        if (entry.subjectKind == subjectKind) return entry;
    }
    return std::nullopt;
}

std::optional<ExtensionServiceItem> ExtensionRouteEntry::playableServiceItem() const
{
    const ExtensionServiceItem *soleCandidate = nullptr;
    int candidateCount = 0;
    for (const auto &entry : serviceItems) {
        if (entry.playable.value_or(false)) return entry;
        if ((entry.subjectKind == "recording" || entry.subjectKind == "track")
            && entry.playable != std::optional<bool>(false)) {
            soleCandidate = &entry;
            ++candidateCount;
        }
    }
    if (candidateCount == 1 && soleCandidate) return *soleCandidate;
    return std::nullopt;
}

std::shared_ptr<const ServiceRoutingTable> ServiceRoutingTable::empty()
{
    static const auto instance = std::make_shared<ServiceRoutingTable>();
    return instance;
}

std::shared_ptr<const ServiceRoutingTable> ServiceRoutingTable::build(
    std::vector<ExtensionRouteEntry> extensions,
    std::unordered_map<std::string, std::string> preferredRoutes,
    ConnectionStorage storage, bool checkingFingerprints)
{
    auto table = std::make_shared<ServiceRoutingTable>();
    table->m_connectionStorage = storage;
    table->m_checkingFingerprints = checkingFingerprints;
    std::ranges::sort(extensions, {}, &ExtensionRouteEntry::id);
    table->m_extensions = std::move(extensions);
    table->m_extensionIndex.reserve(table->m_extensions.size());
    for (std::size_t i = 0; i < table->m_extensions.size(); ++i) {
        const auto &ext = table->m_extensions[i];
        if (ext.id.empty()) continue;
        table->m_extensionIndex.emplace(ext.id, i);
        if (ext.isEligibleForPlayback()) {
            for (const std::string &service : ext.services)
                table->m_eligibleByService[service].push_back(i);
        } else if (ext.isDisabledPlaybackProvider()) {
            for (const std::string &service : ext.services)
                table->m_disabledByService[service].push_back(i);
        }
        if (ext.valid && ext.enabled) {
            for (const std::string &service : ext.services)
                table->m_actionEligibleByService[service].push_back(i);
        } else if (ext.valid && !ext.enabled) {
            for (const std::string &service : ext.services)
                table->m_actionDisabledByService[service].push_back(i);
        }
    }
    for (const auto &[rawService, rawExtId] : preferredRoutes) {
        const std::string service = muzaiten::native::trimUnicode(rawService);
        const std::string extId = muzaiten::native::trimUnicode(rawExtId);
        if (!service.empty() && !extId.empty())
            table->m_preferredRoutes[service] = extId;
    }
    return table;
}

ServiceRouteResult ServiceRoutingTable::routeToSpecificExtension(
    const std::string &extensionId, const std::string &service, const std::string &key,
    const std::string &connectionId, bool requirePlayback) const
{
    if (connectionId == ExtensionCatalogue::extensionOwnerAccountToken) {
        return {ServiceRouteResult::Status::AccountNotSignedIn, extensionId, {}, service, {}, {},
                "Invalid extension account pin."};
    }
    const auto it = m_extensionIndex.find(extensionId);
    if (it == m_extensionIndex.end()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                "Owning extension " + extensionId + " is not installed."};
    }
    const auto &ext = m_extensions[it->second];
    const bool eligible = requirePlayback ? ext.isEligibleForPlayback() : (ext.valid && ext.enabled);
    if (eligible) {
        const std::string uri = MediaRef{ext.id, key}.toUri();
        if (uri.empty()) {
            return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                    "Listing key cannot be represented as a media URI."};
        }
        return {ServiceRouteResult::Status::Routed, ext.id, connectionId, service, uri, {}, {}};
    }
    const bool disabled = requirePlayback ? ext.isDisabledPlaybackProvider() : (ext.valid && !ext.enabled);
    if (disabled) {
        const std::string &displayName = ext.name.empty() ? ext.id : ext.name;
        return {ServiceRouteResult::Status::ExtensionDisabled, ext.id, connectionId, service, {}, {ext.id},
                "Enable extension " + displayName + " to play this item."};
    }
    return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
            "Extension " + ext.id + " does not provide media playback."};
}

ServiceRouteResult ServiceRoutingTable::routePublicListing(const std::string &service, const std::string &key) const
{
    return routePublicListingImpl(service, key, true);
}

ServiceRouteResult ServiceRoutingTable::routePublicListingImpl(
    const std::string &service, const std::string &key, bool requirePlayback) const
{
    if (service.empty() || key.empty()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                "Listing is missing a service or item key."};
    }

    const auto &eligibleMap = requirePlayback ? m_eligibleByService : m_actionEligibleByService;
    const auto eligibleIt = eligibleMap.find(service);
    if (eligibleIt != eligibleMap.end() && !eligibleIt->second.empty()) {
        const auto &indices = eligibleIt->second;
        if (indices.size() == 1) {
            return routeToSpecificExtension(m_extensions[indices.front()].id, service, key, {}, requirePlayback);
        }

        // Multiple eligible providers: operator setting first, then unique primary declarer.
        const auto prefIt = m_preferredRoutes.find(service);
        if (prefIt != m_preferredRoutes.end() && !prefIt->second.empty()) {
            for (const std::size_t idx : indices) {
                if (m_extensions[idx].id == prefIt->second)
                    return routeToSpecificExtension(prefIt->second, service, key, {}, requirePlayback);
            }
        }

        std::string primaryExt;
        int primaryCount = 0;
        std::vector<std::string> candidates;
        candidates.reserve(indices.size());
        for (const std::size_t idx : indices) {
            const auto &ext = m_extensions[idx];
            candidates.push_back(ext.id);
            if (ext.primaryService() == service) {
                primaryExt = ext.id;
                ++primaryCount;
            }
        }
        if (primaryCount == 1)
            return routeToSpecificExtension(primaryExt, service, key, {}, requirePlayback);

        return {ServiceRouteResult::Status::Ambiguous, {}, {}, service, {}, candidates,
                "Several enabled extensions provide " + service + "."};
    }

    const auto &disabledMap = requirePlayback ? m_disabledByService : m_actionDisabledByService;
    const auto disabledIt = disabledMap.find(service);
    if (disabledIt != disabledMap.end() && !disabledIt->second.empty()) {
        const auto &indices = disabledIt->second;
        std::vector<std::string> disabledIds;
        disabledIds.reserve(indices.size());
        for (const std::size_t idx : indices)
            disabledIds.push_back(m_extensions[idx].id);
        const auto &first = m_extensions[indices.front()];
        const std::string &displayName = first.name.empty() ? first.id : first.name;
        const std::string msg = indices.size() == 1
            ? "Enable extension " + displayName + " to play " + service + " items."
            : "Enable an extension for " + service + " to play this item.";
        return {ServiceRouteResult::Status::ExtensionDisabled, first.id, {}, service, {}, disabledIds, msg};
    }

    return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
            "No installed extension provides playback for " + service + "."};
}

ServiceRouteResult ServiceRoutingTable::routeAccountListing(
    const std::string &service, const std::string &key, const std::string &owningExtensionId,
    const std::string &owningAccountId, const std::string &instance, const std::string &savedAccountPin) const
{
    return routeAccountListingImpl(service, key, owningExtensionId, owningAccountId, instance, true, savedAccountPin);
}

ServiceRouteResult ServiceRoutingTable::routeAccountListingImpl(
    const std::string &service, const std::string &key, const std::string &owningExtensionId,
    const std::string &owningAccountId, const std::string &instance, bool requirePlayback,
    const std::string &savedAccountPin) const
{
    if (key.empty()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                "Listing is missing an item key."};
    }

    std::string resolvedExt;
    std::string resolvedAccount;
    if (!owningExtensionId.empty() || !owningAccountId.empty()) {
        if (owningExtensionId.empty() || owningAccountId.empty()) {
            return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                    "Account listing is missing ownership details."};
        }
        if (!instance.empty()) {
            const auto parsed = parseAccountInstance(instance);
            if (!parsed || parsed->first != owningExtensionId || parsed->second != owningAccountId) {
                return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                        "Account listing ownership does not match its instance."};
            }
        }
        resolvedExt = owningExtensionId;
        resolvedAccount = owningAccountId;
    } else if (!service.empty() && instance == service + "/media/recording/recording") {
        resolvedExt = service;
        resolvedAccount = "media";
    } else {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                "Account listing is missing an owning extension or account."};
    }

    const auto it = m_extensionIndex.find(resolvedExt);
    if (it == m_extensionIndex.end()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                "Owning extension " + resolvedExt + " is not installed."};
    }
    const auto &ext = m_extensions[it->second];
    const bool disabled = requirePlayback ? ext.isDisabledPlaybackProvider() : (ext.valid && !ext.enabled);
    if (disabled) {
        const std::string &displayName = ext.name.empty() ? ext.id : ext.name;
        return {ServiceRouteResult::Status::ExtensionDisabled, ext.id, resolvedAccount, service, {}, {ext.id},
                "Enable extension " + displayName + " to play this item."};
    }
    const bool eligible = requirePlayback ? ext.isEligibleForPlayback() : (ext.valid && ext.enabled);
    if (!eligible) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                "Extension " + ext.id + " does not provide media playback."};
    }

    const std::string &displayName = ext.name.empty() ? ext.id : ext.name;
    // Profile-wide legacy extension media observations carry the sentinel account "media"
    // with service == extensionId and instance "<extensionId>/media/recording/recording".
    const bool isLegacyMediaSentinel = resolvedAccount == "media"
        && service == ext.id
        && (instance.empty() || instance == ext.id + "/media/recording/recording");
    const bool isExtensionOwned = resolvedAccount == ExtensionCatalogue::extensionOwnerAccountToken;

    if ((isExtensionOwned || isLegacyMediaSentinel) && !ext.hasAccountConnections()) {
        if (!savedAccountPin.empty()) {
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                    "Sign in to the owning account in " + displayName + " to play this item."};
        }
        return routeToSpecificExtension(ext.id, service, key, {}, requirePlayback);
    }

    if (isLegacyMediaSentinel || isExtensionOwned) {
        if (!savedAccountPin.empty()) {
            if (savedAccountPin == ExtensionCatalogue::extensionOwnerAccountToken) {
                return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                        "Invalid extension account pin."};
            }
            if (m_connectionStorage == ConnectionStorage::Loading) {
                return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, {}, service, {}, {ext.id},
                        "Waiting for accounts to load"};
            }
            if (m_connectionStorage == ConnectionStorage::Unavailable) {
                return {ServiceRouteResult::Status::NoProvider, ext.id, {}, service, {}, {ext.id},
                        "Extension account storage is unavailable."};
            }
            if (ext.usesConnections) {
                if (const auto active = connectionForAccountPin(ext.id, savedAccountPin)) {
                    return routeToSpecificExtension(ext.id, service, key, *active, requirePlayback);
                }
            }
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, savedAccountPin, service, {}, {ext.id},
                    "Sign in to the owning account in " + displayName + " to play this item."};
        }
        if (!ext.usesConnections) {
            return {ServiceRouteResult::Status::NoProvider, ext.id, {}, service, {}, {ext.id},
                    "No account is available to play this item in " + displayName + "."};
        }
        if (m_connectionStorage == ConnectionStorage::Loading) {
            return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, {}, service, {}, {ext.id},
                    "Waiting for accounts to load"};
        }
        if (m_connectionStorage == ConnectionStorage::Unavailable) {
            return {ServiceRouteResult::Status::NoProvider, ext.id, {}, service, {}, {ext.id},
                    "Extension account storage is unavailable."};
        }
        if (ext.activeConnectionId.empty()) {
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                    "Sign in to " + displayName + " to play this item."};
        }
        const auto accounts = ext.eligibleAccounts();
        if (accounts.size() == 1) {
            return routeToSpecificExtension(ext.id, service, key, ext.activeConnectionId, requirePlayback);
        }
        if (accounts.size() > 1) {
            return {ServiceRouteResult::Status::ChooseAccount, ext.id, {}, service, {}, {ext.id},
                    "Choose an account in " + displayName + " to play this item."};
        }
        return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                "Sign in to " + displayName + " to play this item."};
    }

    if (m_connectionStorage == ConnectionStorage::Loading) {
        return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, resolvedAccount, service, {}, {ext.id},
                "Waiting for accounts to load"};
    }
    if (m_connectionStorage == ConnectionStorage::Unavailable) {
        return {ServiceRouteResult::Status::NoProvider, ext.id, resolvedAccount, service, {}, {ext.id},
                "Extension account storage is unavailable."};
    }
    if (!ext.usesConnections || ext.activeConnectionId.empty()) {
        return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, resolvedAccount, service, {}, {ext.id},
                "Sign in to the owning account in " + displayName + " to play this item."};
    }
    const bool accountMatches = !ext.activeAccountId.empty()
        && (resolvedAccount == ext.activeAccountId || containsString(ext.activeAccountConnectionIds, resolvedAccount));
    if (!accountMatches) {
        return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, resolvedAccount, service, {}, {ext.id},
                "Sign in to the owning account in " + displayName + " to play this item."};
    }
    return routeToSpecificExtension(ext.id, service, key, ext.activeConnectionId, requirePlayback);
}

std::optional<std::string> ServiceRoutingTable::connectionForAccountPin(const std::string &extensionId, const std::string &pin) const
{
    if (!observationOwnersReady()) return std::nullopt;
    if (pin.empty()) return std::string{};
    if (pin == ExtensionCatalogue::extensionOwnerAccountToken) return std::nullopt;
    const auto it = m_extensionIndex.find(extensionId);
    if (it == m_extensionIndex.end()) return std::nullopt;
    const auto &ext = m_extensions[it->second];
    if (!ext.enabled || ext.activeConnectionId.empty()) return std::nullopt;
    const auto pinIt = ext.accountPinsByConnection.find(pin);
    const std::string &account = pinIt != ext.accountPinsByConnection.end() ? pinIt->second : pin;
    if (ext.activeConnectionId != pin && ext.activeAccountId != account
        && !containsString(ext.activeAccountConnectionIds, pin)) return std::nullopt;
    return ext.activeConnectionId;
}

ServiceRouteResult ServiceRoutingTable::routeTrack(const Track &track, TrackUse use) const
{
    using Status = ServiceRouteResult::Status;
    const bool requirePlayback = use == TrackUse::Playback;
    if (track.localFile) return {Status::Routed, {}, {}, {}, track.path, {}, {}};
    if (!track.extensionListingError.empty())
        return {Status::NoProvider, {}, {}, {}, {}, {}, track.extensionListingError};
    if (track.extensionConnectionId == ExtensionCatalogue::extensionOwnerAccountToken) {
        return {Status::AccountNotSignedIn, {}, {}, {}, {}, {},
                "Invalid extension account pin."};
    }
    if (m_checkingFingerprints && track.hasServiceSource())
        return {Status::ConnectionsLoading, {}, {}, {}, {}, {}, "Checking extension approvals"};
    auto ref = MediaRef::fromUri(track.path);
    ServiceRouteResult route;
    bool handledListing = false;
    if (track.extensionListing) {
        const auto &listing = *track.extensionListing;
        if (!listing.accountScoped) {
            route = routePublicListingImpl(listing.service, listing.key, requirePlayback);
            handledListing = true;
            if (!track.extensionConnectionId.empty()) {
                std::string pinExt = !route.extensionId.empty() ? route.extensionId
                    : (ref ? ref->extensionId : std::string{});
                if (ref && !ref->extensionId.empty() && !pinExt.empty() && pinExt != ref->extensionId) {
                    const auto refExt = extension(ref->extensionId);
                    if (refExt && containsString(refExt->services, listing.service)) {
                        route = routeToSpecificExtension(ref->extensionId, listing.service, listing.key, {}, requirePlayback);
                        pinExt = ref->extensionId;
                    } else {
                        return {Status::AccountNotSignedIn, ref->extensionId, track.extensionConnectionId, listing.service,
                                {}, {ref->extensionId},
                                "Sign in to the owning account to play this item."};
                    }
                } else if (route.status == Status::Ambiguous && ref && !ref->extensionId.empty()) {
                    const auto refExt = extension(ref->extensionId);
                    if (refExt && containsString(refExt->services, listing.service)) {
                        route = routeToSpecificExtension(ref->extensionId, listing.service, listing.key, {}, requirePlayback);
                        pinExt = ref->extensionId;
                    }
                }
                if (route.status == Status::Routed) {
                    if (m_connectionStorage == ConnectionStorage::Loading) {
                        return {Status::ConnectionsLoading, pinExt, {}, route.service, {},
                                pinExt.empty() ? std::vector<std::string>{} : std::vector<std::string>{pinExt},
                                "Waiting for accounts to load"};
                    }
                    if (m_connectionStorage == ConnectionStorage::Unavailable) {
                        return {Status::NoProvider, pinExt, {}, route.service, {},
                                pinExt.empty() ? std::vector<std::string>{} : std::vector<std::string>{pinExt},
                                "Extension account storage is unavailable."};
                    }
                    const auto ext = extension(pinExt);
                    if (ext && ext->usesConnections) {
                        if (const auto active = connectionForAccountPin(pinExt, track.extensionConnectionId)) {
                            route.connectionId = *active;
                        } else {
                            const std::string &displayName = ext->name.empty() ? ext->id : ext->name;
                            return {Status::AccountNotSignedIn, pinExt, track.extensionConnectionId, route.service,
                                    {}, {pinExt},
                                    "Sign in to the owning account in " + displayName + " to play this item."};
                        }
                    } else {
                        return {Status::AccountNotSignedIn, pinExt, track.extensionConnectionId, route.service,
                                {}, pinExt.empty() ? std::vector<std::string>{} : std::vector<std::string>{pinExt},
                                "Sign in to the owning account to play this item."};
                    }
                }
            }
        } else {
            route = routeAccountListingImpl(listing.service, listing.key, listing.ownerExtension,
                                            listing.ownerAccount, listing.instance, requirePlayback,
                                            track.extensionConnectionId);
            handledListing = true;
        }
    }
    if (!handledListing) {
        if (!ref) return {Status::Routed, {}, {}, {}, track.path, {}, {}};
        const auto ext = extension(ref->extensionId);
        const auto service = ext ? ext->primaryService() : std::string{};
        route = routeToSpecificExtension(ref->extensionId, service, ref->item, {}, requirePlayback);
        if (route.status == Status::Routed && !track.extensionConnectionId.empty()) {
            if (m_connectionStorage == ConnectionStorage::Loading)
                return {Status::ConnectionsLoading, ref->extensionId, {}, service, {}, {},
                        "Waiting for accounts to load"};
            if (m_connectionStorage == ConnectionStorage::Unavailable)
                return {Status::NoProvider, ref->extensionId, {}, service, {}, {},
                        "Extension account storage is unavailable."};
            if (ext && ext->usesConnections) {
                if (const auto active = connectionForAccountPin(ref->extensionId, track.extensionConnectionId)) {
                    route.connectionId = *active;
                } else {
                    return {Status::AccountNotSignedIn, ref->extensionId, {}, service, {}, {},
                            "Sign in to the owning account to play this item."};
                }
            } else {
                return {Status::AccountNotSignedIn, ref->extensionId, {}, service, {}, {},
                        "Sign in to the owning account to play this item."};
            }
        }
    }
    if (route.status == Status::Routed && requirePlayback) {
        if (const auto ext = extension(route.extensionId); ext) {
            if (ext->accountAuthExpired) {
                return {Status::AccountNotSignedIn, ext->id, route.connectionId, route.service, {}, {ext->id},
                        "Sign-in required. Open Accounts and activity to connect or sign in."};
            }
            if (ext->usesConnections && ext->activeConnectionId.empty()) {
                if (m_connectionStorage == ConnectionStorage::Loading) {
                    return {Status::ConnectionsLoading, ext->id, {}, route.service, {}, {ext->id},
                            "Waiting for accounts to load"};
                }
                if (m_connectionStorage == ConnectionStorage::Unavailable) {
                    return {Status::NoProvider, ext->id, {}, route.service, {}, {ext->id},
                            "Extension account storage is unavailable."};
                }
                const std::string &displayName = ext->name.empty() ? ext->id : ext->name;
                return {Status::AccountNotSignedIn, ext->id, {}, route.service, {}, {ext->id},
                        "Sign in to " + displayName + " to play this item."};
            }
        }
    }
    return route;
}

std::string ServiceRoutingTable::playbackWaitReason(const Track &track, const ServiceRouteResult &route) const
{
    (void)track;
    if (route.status == ServiceRouteResult::Status::ConnectionsLoading) return route.message;
    if (route.status != ServiceRouteResult::Status::Routed) return {};
    const auto it = m_extensionIndex.find(route.extensionId);
    if (it == m_extensionIndex.end()) return {};
    const auto &ext = m_extensions[it->second];
    if (m_connectionStorage == ConnectionStorage::Loading && (ext.reportsPlayback || ext.usesConnections))
        return "Waiting for accounts to load";
    if (ext.retryingHello) return "Waiting for the extension to restart";
    return {};
}

std::string ServiceRoutingTable::artworkConnection(const ServiceRouteResult &route) const
{
    if (route.status != ServiceRouteResult::Status::Routed) return {};
    if (!route.connectionId.empty()) return route.connectionId;
    const auto it = m_extensionIndex.find(route.extensionId);
    return it == m_extensionIndex.end() ? std::string{} : m_extensions[it->second].activeConnectionId;
}

std::optional<ExtensionRouteEntry> ServiceRoutingTable::extension(const std::string &extensionId) const
{
    const auto it = m_extensionIndex.find(extensionId);
    if (it == m_extensionIndex.end()) return std::nullopt;
    return m_extensions[it->second];
}

std::string ServiceRoutingTable::primaryService(const std::string &extensionId) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->primaryService() : std::string{};
}

std::vector<std::string> ServiceRoutingTable::declaredServices(const std::string &extensionId) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->services : std::vector<std::string>{};
}

std::optional<ExtensionServiceItem> ServiceRoutingTable::serviceItem(
    const std::string &extensionId, std::string_view subjectKind) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->serviceItemFor(subjectKind) : std::nullopt;
}

std::optional<ExtensionServiceItem> ServiceRoutingTable::playableServiceItem(const std::string &extensionId) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->playableServiceItem() : std::nullopt;
}

std::vector<ExtensionRouteEntry> ServiceRoutingTable::eligibleProviders(const std::string &service) const
{
    std::vector<ExtensionRouteEntry> out;
    const auto it = m_eligibleByService.find(service);
    if (it == m_eligibleByService.end()) return out;
    out.reserve(it->second.size());
    for (const std::size_t idx : it->second) out.push_back(m_extensions[idx]);
    return out;
}

std::string ServiceRoutingTable::preferredExtension(const std::string &service) const
{
    const auto it = m_preferredRoutes.find(service);
    return it != m_preferredRoutes.end() ? it->second : std::string{};
}

DerivedPlaybackRefs ServiceRoutingTable::derivePlaybackRefs(const std::string &extensionId, const std::string &itemKey) const
{
    const auto ext = extension(extensionId);
    const auto playable = ext ? ext->playableServiceItem() : std::nullopt;
    const std::string primary = ext ? ext->primaryService() : std::string{};
    ExtensionCatalogue::Reference subjectRef;
    if (playable && !playable->service.empty() && !playable->item.empty()) {
        subjectRef = {playable->service, playable->item, itemKey};
    } else if (!primary.empty()) {
        subjectRef = {primary, "recording", itemKey};
    } else {
        subjectRef = {extensionId, "recording", itemKey};
    }
    const std::string &listingService = !primary.empty() ? primary : subjectRef.service;
    const ExtensionCatalogue::Reference listingRef{listingService, subjectRef.item, itemKey};
    return {std::move(subjectRef), std::move(listingRef)};
}

bool ServiceRoutingTable::operator==(const ServiceRoutingTable &other) const
{
    return m_checkingFingerprints == other.m_checkingFingerprints
        && m_connectionStorage == other.m_connectionStorage
        && m_extensions == other.m_extensions && m_preferredRoutes == other.m_preferredRoutes;
}

ExtensionCatalogue::ObservationScope effectiveExtensionScope(
    const ServiceRoutingTable &routing,
    const std::string &extensionId,
    ExtensionCatalogue::ReportedScope reportedScope,
    const ExtensionCatalogue::Reference &subjectRef,
    const std::string &listingService)
{
    using ExtensionCatalogue::ObservationScope;
    using ExtensionCatalogue::ReportedScope;
    if (reportedScope != ReportedScope::Public) return ObservationScope::Account;
    const auto ext = routing.extension(extensionId);
    if (!ext || !containsString(ext->services, subjectRef.service)) return ObservationScope::Account;
    if (!muzaiten::musicdata::matchesRegisteredServiceKey(subjectRef.service, subjectRef.item, subjectRef.key)) {
        return ObservationScope::Account;
    }
    if (!listingService.empty()) {
        if (!containsString(ext->services, listingService)
            || !muzaiten::musicdata::isRegisteredService(listingService)) {
            return ObservationScope::Account;
        }
    }
    return ObservationScope::Public;
}

bool isEffectivePublicCatalogueSource(
    const ServiceRoutingTable &routing,
    const std::string &extensionId,
    const ExtensionCatalogue::Source &source,
    const std::string &listingService)
{
    return effectiveExtensionScope(routing, extensionId, source.reportedScope, source.ref, listingService)
        == ExtensionCatalogue::ObservationScope::Public;
}

void applyEffectiveCatalogueScope(
    Track &track,
    const ServiceRoutingTable *routing,
    const std::string &extensionId,
    const std::string &sessionConnectionId,
    const ExtensionCatalogue::Source &source,
    bool playable)
{
    const std::string listingSvc = (routing && playable) ? routing->primaryService(extensionId) : std::string{};
    if (routing && isEffectivePublicCatalogueSource(*routing, extensionId, source, listingSvc)) {
        track.extensionListing = TrackListingIdentity{
            .service = source.ref.service,
            .key = source.ref.key,
            .ownerExtension = {},
            .ownerAccount = {},
            .instance = {},
            .accountScoped = false,
        };
        track.extensionConnectionId.clear();
    } else {
        track.extensionListing.reset();
        track.extensionConnectionId = sessionConnectionId;
    }
}

void applyEffectiveActionItemScope(
    Track &track,
    const ServiceRoutingTable *routing,
    const std::string &extensionId,
    const std::string &sessionConnectionId,
    const std::string &wireScope,
    const std::string &wireService,
    const std::string &itemKey,
    const std::string &itemListingId)
{
    using ExtensionCatalogue::ObservationScope;
    using ExtensionCatalogue::ReportedScope;
    const std::string normalizedScope = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(wireScope));
    const std::string trimmedService = muzaiten::native::trimUnicode(wireService);
    if (routing && normalizedScope == "public") {
        const auto refs = routing->derivePlaybackRefs(extensionId, itemKey);
        ExtensionCatalogue::Reference subjectRef = refs.subjectRef;
        if (!trimmedService.empty() && trimmedService != refs.subjectRef.service
            && trimmedService != refs.listingRef.service) {
            subjectRef = {trimmedService, refs.subjectRef.item, itemKey};
            if (const auto ext = routing->extension(extensionId)) {
                for (const auto &si : ext->serviceItems) {
                    if (si.service == trimmedService && !si.item.empty()
                        && (si.playable.value_or(false)
                            || si.subjectKind == "recording"
                            || si.subjectKind == "track")) {
                        subjectRef = {si.service, si.item, itemKey};
                        break;
                    }
                }
            }
        }
        const std::string &listingSvc = !refs.listingRef.service.empty() ? refs.listingRef.service : subjectRef.service;
        if (effectiveExtensionScope(*routing, extensionId, ReportedScope::Public, subjectRef, listingSvc)
            == ObservationScope::Public) {
            const std::string &resolvedService = !trimmedService.empty() ? trimmedService : listingSvc;
            track.extensionListing = TrackListingIdentity{
                .service = resolvedService,
                .key = itemKey,
                .ownerExtension = {},
                .ownerAccount = {},
                .instance = {},
                .accountScoped = false,
            };
            track.extensionConnectionId.clear();
            return;
        }
    }
    track.extensionListing.reset();
    if (itemListingId.empty()) {
        track.extensionConnectionId = sessionConnectionId;
    }
}

std::optional<ExtensionTrackOwnerKey> extensionTrackOwnerKey(
    const Track &track,
    const ServiceRoutingTable *routing,
    const ServiceRouteResult *resolvedRoute,
    const std::string *fallbackActiveConnection)
{
    using ExtensionCatalogue::ObservationScope;
    using ExtensionCatalogue::extensionOwnerAccountToken;
    if (!track.hasServiceSource() || (routing && !routing->observationOwnersReady())) return std::nullopt;
    if (track.extensionConnectionId == extensionOwnerAccountToken) return std::nullopt;

    std::optional<ServiceRouteResult> computedRoute;
    const ServiceRouteResult *route = resolvedRoute;
    if (!route && routing) {
        computedRoute = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        route = &*computedRoute;
    }

    std::optional<MediaRef> ref;
    if (route && route->status == ServiceRouteResult::Status::Routed && !route->uri.empty()) {
        ref = MediaRef::fromUri(route->uri);
    }
    if (!ref) ref = MediaRef::fromUri(track.path);
    if (!ref && track.extensionListing && !track.extensionListing->ownerExtension.empty()
        && !track.extensionListing->key.empty()) {
        ref = MediaRef{track.extensionListing->ownerExtension, track.extensionListing->key};
    }
    if (!ref || ref->extensionId.empty() || ref->item.empty()) return std::nullopt;

    const std::string uri = ref->toUri();
    const std::string extId = ref->extensionId;

    if (track.extensionListing && !track.extensionListing->accountScoped && track.extensionConnectionId.empty()) {
        return ExtensionTrackOwnerKey{uri, ObservationScope::Public, extId, {}};
    }

    const auto normalizeAccount = [&](const std::string &raw) -> std::string {
        if (routing && !raw.empty() && raw != extensionOwnerAccountToken && raw != "media") {
            if (const auto active = routing->connectionForAccountPin(extId, raw); active && !active->empty())
                return *active;
        }
        return raw;
    };

    std::string account;
    if (!track.extensionConnectionId.empty()) {
        account = normalizeAccount(track.extensionConnectionId);
    } else if (track.extensionListing && track.extensionListing->accountScoped) {
        const std::string &ownerAcct = track.extensionListing->ownerAccount;
        const bool isSentinel = ownerAcct.empty() || ownerAcct == "media"
            || ownerAcct == extensionOwnerAccountToken;
        if (!isSentinel) {
            account = normalizeAccount(ownerAcct);
        } else if (route && route->status == ServiceRouteResult::Status::Routed && !route->connectionId.empty()) {
            account = route->connectionId;
        } else if (routing) {
            const auto ext = routing->extension(extId);
            if (!ext || !ext->hasAccountConnections()) {
                account = std::string(extensionOwnerAccountToken);
            } else {
                if (ownerAcct == extensionOwnerAccountToken) return std::nullopt;
                account = ownerAcct.empty() ? std::string("media") : ownerAcct;
            }
        } else if (fallbackActiveConnection && !fallbackActiveConnection->empty()) {
            account = *fallbackActiveConnection;
        } else {
            account = ownerAcct.empty() ? std::string(extensionOwnerAccountToken) : ownerAcct;
        }
    } else if (route && route->status == ServiceRouteResult::Status::Routed && !route->connectionId.empty()) {
        account = route->connectionId;
    } else if (routing) {
        const auto ext = routing->extension(extId);
        if (ext && ext->hasAccountConnections()) {
            if (ext->activeConnectionId.empty()) return std::nullopt;
            account = ext->activeConnectionId;
        } else {
            account = std::string(extensionOwnerAccountToken);
        }
    } else if (fallbackActiveConnection && !fallbackActiveConnection->empty()) {
        account = *fallbackActiveConnection;
    } else if (!route || route->status == ServiceRouteResult::Status::Routed) {
        account = std::string(extensionOwnerAccountToken);
    } else {
        return std::nullopt;
    }

    if (account.empty()) return std::nullopt;
    return ExtensionTrackOwnerKey{uri, ObservationScope::Account, extId, account};
}

std::string trackFlagCacheKey(const Track &track, const ServiceRoutingTable *routing)
{
    if (!track.hasServiceSource()) return track.path;
    if (routing && !routing->observationOwnersReady()) return {};
    if (const auto owner = extensionTrackOwnerKey(track, routing); owner && owner->valid())
        return owner->cacheKey();
    if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
        return "ext-rec|" + track.localCatalogue->recording + "|" + track.path;
    }
    return track.path;
}

std::string extensionAlbumCacheKey(const ExtensionTrackOwnerKey &owner, const std::string &albumKey)
{
    std::string out = "ext-alb|";
    out.push_back(owner.isPublic() ? '0' : '1');
    out.push_back('|');
    out.append(owner.extension);
    out.push_back('|');
    if (!owner.isPublic()) out.append(owner.account);
    out.push_back('|');
    out.append(albumKey);
    return out;
}
