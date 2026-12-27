#pragma once

#include "core/MediaRef.h"
#include "core/Track.h"
#include "extensions/ServiceTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace muzaiten::domain {
class CoreStore;
struct CoreViewOptions;
}

struct ExtensionRouteEntry {
    std::string id;
    std::string name;
    bool valid = false;
    bool enabled = false;
    bool declaresMediaResolve = false;
    bool grantedMediaResolve = false;
    bool usesConnections = false;
    bool reportsPlayback = false;
    bool declaresConnections = false;
    bool accountAuthExpired = false;
    bool retryingHello = false;
    std::vector<std::string> services;
    std::vector<ExtensionServiceItem> serviceItems;
    std::string activeConnectionId;
    std::string activeAccountId;
    std::vector<std::string> activeAccountConnectionIds;
    std::vector<std::string> connectedAccountIds;
    std::unordered_map<std::string, std::string> accountPinsByConnection;

    bool isEligibleForPlayback() const { return valid && enabled && grantedMediaResolve; }
    bool isDisabledPlaybackProvider() const { return valid && declaresMediaResolve && !isEligibleForPlayback(); }
    std::string primaryService() const { return services.empty() ? std::string{} : services.front(); }
    std::vector<std::string> eligibleAccounts() const;
    bool hasAccountConnections() const
    {
        return declaresConnections || usesConnections || !activeConnectionId.empty() || !eligibleAccounts().empty();
    }
    std::optional<ExtensionServiceItem> serviceItemFor(std::string_view subjectKind) const;
    std::optional<ExtensionServiceItem> playableServiceItem() const;
    bool operator==(const ExtensionRouteEntry &) const = default;
};

struct ServiceRouteResult {
    enum class Status { Routed, Ambiguous, ExtensionDisabled, ConnectionsLoading, AccountNotSignedIn, ChooseAccount, NoProvider };
    Status status = Status::NoProvider;
    std::string extensionId;
    std::string connectionId;
    std::string service;
    std::string uri;
    std::vector<std::string> candidates;
    std::string message;
    bool operator==(const ServiceRouteResult &) const = default;
};

struct DerivedPlaybackRefs {
    ExtensionCatalogue::Reference subjectRef;
    ExtensionCatalogue::Reference listingRef;
};

struct ExtensionObservationMatch {
    std::string recordingId;
    std::string listingId;
    std::optional<ExtensionCatalogue::ObservationScope> scope;
    std::string account;
    bool collisionRefused = false;
    bool fromHeldListing = false;
    bool pairConflict = false;

    bool found() const { return !recordingId.empty(); }
};

// Canonical owner coordinate for extension-backed tracks, caches, patches, and edits.
// Public coordinates carry an empty account and never match account-scoped coordinates.
struct ExtensionTrackOwnerKey {
    std::string uri;
    ExtensionCatalogue::ObservationScope scope = ExtensionCatalogue::ObservationScope::Account;
    std::string extension;
    std::string account;

    bool valid() const
    {
        if (uri.empty() || extension.empty()) return false;
        if (scope == ExtensionCatalogue::ObservationScope::Public)
            return account.empty();
        return !account.empty();
    }
    bool isPublic() const { return scope == ExtensionCatalogue::ObservationScope::Public; }
    bool operator==(const ExtensionTrackOwnerKey &) const = default;
    std::string cacheKey() const
    {
        std::string out = "ext-owner|";
        out.push_back(scope == ExtensionCatalogue::ObservationScope::Public ? '0' : '1');
        out.push_back('|');
        out.append(extension);
        out.push_back('|');
        if (scope != ExtensionCatalogue::ObservationScope::Public) out.append(account);
        out.push_back('|');
        out.append(uri);
        return out;
    }
};

namespace std {
template <>
struct hash<ExtensionTrackOwnerKey> {
    std::size_t operator()(const ExtensionTrackOwnerKey &key) const noexcept
    {
        std::size_t h = std::hash<std::string>{}(key.uri);
        h ^= std::hash<int>{}(static_cast<int>(key.scope)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<std::string>{}(key.extension) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<std::string>{}(key.account) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};
} // namespace std

// Immutable snapshot of manifest-declared service routing built by ExtensionHost.
class ServiceRoutingTable final {
public:
    static inline const std::string settingPrefix = "extensions.serviceRoute.";

    enum class ConnectionStorage { Loading, Loaded, Unavailable };

    static std::shared_ptr<const ServiceRoutingTable> empty();
    static std::shared_ptr<const ServiceRoutingTable> build(
        std::vector<ExtensionRouteEntry> extensions,
        std::unordered_map<std::string, std::string> preferredRoutes = {},
        ConnectionStorage storage = ConnectionStorage::Loaded,
        bool checkingFingerprints = false);

    bool checkingFingerprints() const { return m_checkingFingerprints; }
    bool observationOwnersReady() const { return !m_checkingFingerprints && m_connectionStorage == ConnectionStorage::Loaded; }
    ConnectionStorage connectionStorage() const { return m_connectionStorage; }
    bool isEmpty() const { return m_extensions.empty(); }
    const std::unordered_map<std::string, std::string> &preferredRoutes() const { return m_preferredRoutes; }

    ServiceRouteResult routePublicListing(const std::string &service, const std::string &key) const;
    ServiceRouteResult routeAccountListing(const std::string &service, const std::string &key,
                                           const std::string &owningExtensionId = {},
                                           const std::string &owningAccountId = {},
                                           const std::string &instance = {},
                                           const std::string &savedAccountPin = {}) const;
    enum class TrackUse { Playback, ExtensionAction };
    ServiceRouteResult routeTrack(const Track &track, TrackUse use = TrackUse::Playback) const;
    std::string playbackWaitReason(const Track &track, const ServiceRouteResult &route) const;
    std::string artworkConnection(const ServiceRouteResult &route) const;
    DerivedPlaybackRefs derivePlaybackRefs(const std::string &extensionId, const std::string &itemKey) const;

    // An empty pin permits the ordinary route. A nonempty pin must belong to the active account.
    std::optional<std::string> connectionForAccountPin(const std::string &extensionId, const std::string &pin) const;
    std::optional<ExtensionRouteEntry> extension(const std::string &extensionId) const;
    std::string primaryService(const std::string &extensionId) const;
    std::vector<std::string> declaredServices(const std::string &extensionId) const;
    std::optional<ExtensionServiceItem> serviceItem(const std::string &extensionId, std::string_view subjectKind) const;
    std::optional<ExtensionServiceItem> playableServiceItem(const std::string &extensionId) const;
    std::vector<ExtensionRouteEntry> eligibleProviders(const std::string &service) const;
    std::string preferredExtension(const std::string &service) const;

    bool operator==(const ServiceRoutingTable &other) const;

private:
    ServiceRouteResult routeToSpecificExtension(const std::string &extensionId, const std::string &service,
                                                const std::string &key, const std::string &connectionId = {},
                                                bool requirePlayback = true) const;
    ServiceRouteResult routePublicListingImpl(const std::string &service, const std::string &key,
                                              bool requirePlayback) const;
    ServiceRouteResult routeAccountListingImpl(const std::string &service, const std::string &key,
                                               const std::string &owningExtensionId,
                                               const std::string &owningAccountId,
                                               const std::string &instance,
                                               bool requirePlayback,
                                               const std::string &savedAccountPin = {}) const;

    bool m_checkingFingerprints = false;
    ConnectionStorage m_connectionStorage = ConnectionStorage::Loaded;
    std::vector<ExtensionRouteEntry> m_extensions;
    std::unordered_map<std::string, std::size_t> m_extensionIndex;
    std::unordered_map<std::string, std::vector<std::size_t>> m_eligibleByService;
    std::unordered_map<std::string, std::vector<std::size_t>> m_disabledByService;
    std::unordered_map<std::string, std::vector<std::size_t>> m_actionEligibleByService;
    std::unordered_map<std::string, std::vector<std::size_t>> m_actionDisabledByService;
    std::unordered_map<std::string, std::string> m_preferredRoutes;
};

// Single authoritative effective-scope decision for an extension coordinate claim.
// A coordinate is Public only when claimed Public, its service (and optional listing
// service) is declared on the extension, and its (service, item, key) passes registry
// validation. Every path (projection, provenance, admission, lookup) shares this rule.
ExtensionCatalogue::ObservationScope effectiveExtensionScope(
    const ServiceRoutingTable &routing,
    const std::string &extensionId,
    ExtensionCatalogue::ReportedScope reportedScope,
    const ExtensionCatalogue::Reference &subjectRef,
    const std::string &listingService = {});

bool isEffectivePublicCatalogueSource(
    const ServiceRoutingTable &routing,
    const std::string &extensionId,
    const ExtensionCatalogue::Source &source,
    const std::string &listingService = {});

// Applies the single effective-scope rule to a Track projected from a catalogue Item.
void applyEffectiveCatalogueScope(
    Track &track,
    const ServiceRoutingTable *routing,
    const std::string &extensionId,
    const std::string &sessionConnectionId,
    const ExtensionCatalogue::Source &source,
    bool playable = true);

// Applies the single effective-scope rule to a Track projected from an action items entry.
void applyEffectiveActionItemScope(
    Track &track,
    const ServiceRoutingTable *routing,
    const std::string &extensionId,
    const std::string &sessionConnectionId,
    const std::string &wireScope,
    const std::string &wireService,
    const std::string &itemKey,
    const std::string &itemListingId = {});

// Single authoritative effective-owner function shared by admission, lookup, projections,
// caches, rating updates, and the player. When `routing` is null (e.g., unit-test mock
// MediaResolver), `fallbackActiveConnection` supplies the active connection if any;
// `@extension` applies only when the extension has no account connection.
std::optional<ExtensionTrackOwnerKey> extensionTrackOwnerKey(
    const Track &track,
    const ServiceRoutingTable *routing = nullptr,
    const ServiceRouteResult *resolvedRoute = nullptr,
    const std::string *fallbackActiveConnection = nullptr);

std::string trackFlagCacheKey(const Track &track, const ServiceRoutingTable *routing = nullptr);
std::string extensionAlbumCacheKey(const ExtensionTrackOwnerKey &owner, const std::string &albumKey);

// Count of dual-annotated legacy-vs-account coordinate conflicts detected during lookup.
std::uint64_t observationPairConflictCount();

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const Track &track);

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const MediaRef &ref,
    const std::string &connectionPin = {});

struct PublicExtensionMetadata {
    std::string title;
    std::int64_t durationMs = 0;
    bool found = false;
};

using PublicMetadataCacheLookup = std::function<std::optional<PublicExtensionMetadata>(const Track &)>;

// Fail-closed Shared display helper for extension listing rows.
// Title and duration come only from held public catalogue metadata (Core public
// catalogue-metadata/1, checked public catalogue provenance, or the public metadata cache),
// never from the row's own display fields. When none is held, title is empty and durationMs is 0.
Track::PersistedDisplayFields sharedExtensionDisplayFields(
    const Track &track,
    const muzaiten::domain::CoreStore *core,
    const ServiceRoutingTable *routing,
    const PublicMetadataCacheLookup &publicCacheLookup = {},
    const muzaiten::domain::CoreViewOptions *viewOptions = nullptr);

// Extension-facing display policy for reads targeted at (extensionId, connectionId).
// Non-extension rows and account-scoped rows owned by the caller keep their private display.
// Public extension listings keep private display only when the mask is intact and the caller
// is the exact supplier; all other reads take sharedExtensionDisplayFields.
Track::PersistedDisplayFields extensionFacingDisplayFields(
    const Track &track,
    const std::string &extensionId,
    const std::string &connectionId,
    const std::unordered_set<std::string> &allowedConnections,
    const muzaiten::domain::CoreStore *core,
    const ServiceRoutingTable *routing,
    const PublicMetadataCacheLookup &publicCacheLookup = {},
    const muzaiten::domain::CoreViewOptions *viewOptions = nullptr);
