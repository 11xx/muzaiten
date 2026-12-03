#include "extensions/ServiceRouting.h"
#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <QSet>
#include <algorithm>
#include <array>

QStringList ExtensionRouteEntry::eligibleAccounts() const
{
    QSet<QString> accounts;
    if (!connectedAccountIds.isEmpty()) {
        for (const QString &acct : connectedAccountIds) {
            if (!acct.isEmpty()) accounts.insert(acct);
        }
        if (!activeAccountId.isEmpty()) accounts.insert(activeAccountId);
    } else {
        if (!activeAccountId.isEmpty()) accounts.insert(activeAccountId);
        for (auto it = accountPinsByConnection.constBegin(); it != accountPinsByConnection.constEnd(); ++it) {
            if (!it.value().isEmpty()) accounts.insert(it.value());
        }
        if (accounts.isEmpty() && !activeConnectionId.isEmpty())
            accounts.insert(activeConnectionId);
    }
    QStringList out(accounts.begin(), accounts.end());
    std::ranges::sort(out);
    return out;
}

std::optional<ExtensionServiceItem> ExtensionRouteEntry::serviceItemFor(QStringView subjectKind) const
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
        if ((entry.subjectKind == QLatin1String("recording") || entry.subjectKind == QLatin1String("track"))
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
    QVector<ExtensionRouteEntry> extensions,
    QHash<QString, QString> preferredRoutes, ConnectionStorage storage)
{
    auto table = std::make_shared<ServiceRoutingTable>();
    table->m_connectionStorage = storage;
    std::ranges::sort(extensions, {}, &ExtensionRouteEntry::id);
    table->m_extensions = std::move(extensions);
    table->m_extensionIndex.reserve(table->m_extensions.size());
    for (qsizetype i = 0; i < table->m_extensions.size(); ++i) {
        const auto &ext = table->m_extensions.at(i);
        if (ext.id.isEmpty()) continue;
        table->m_extensionIndex.insert(ext.id, i);
        if (ext.isEligibleForPlayback()) {
            for (const QString &service : ext.services)
                table->m_eligibleByService[service].append(i);
        } else if (ext.isDisabledPlaybackProvider()) {
            for (const QString &service : ext.services)
                table->m_disabledByService[service].append(i);
        }
        if (ext.valid && ext.enabled) {
            for (const QString &service : ext.services)
                table->m_actionEligibleByService[service].append(i);
        } else if (ext.valid && !ext.enabled) {
            for (const QString &service : ext.services)
                table->m_actionDisabledByService[service].append(i);
        }
    }
    for (auto it = preferredRoutes.constBegin(); it != preferredRoutes.constEnd(); ++it) {
        const QString service = it.key().trimmed();
        const QString extId = it.value().trimmed();
        if (!service.isEmpty() && !extId.isEmpty())
            table->m_preferredRoutes.insert(service, extId);
    }
    return table;
}

namespace {
std::optional<std::pair<QString, QString>> parseAccountInstance(const QString &instance)
{
    const QStringList parts = instance.split(QLatin1Char('/'));
    if (parts.size() < 3 || parts.at(0).isEmpty() || parts.at(1).isEmpty())
        return std::nullopt;
    return std::pair{parts.at(0), parts.at(1)};
}
} // namespace

ServiceRouteResult ServiceRoutingTable::routeToSpecificExtension(
    const QString &extensionId, const QString &service, const QString &key, const QString &connectionId,
    bool requirePlayback) const
{
    if (connectionId == ExtensionCatalogue::extensionOwnerAccountToken) {
        return {ServiceRouteResult::Status::AccountNotSignedIn, extensionId, {}, service, {}, {},
                QStringLiteral("Invalid extension account pin.")};
    }
    const auto it = m_extensionIndex.constFind(extensionId);
    if (it == m_extensionIndex.cend()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                QStringLiteral("Owning extension %1 is not installed.").arg(extensionId)};
    }
    const auto &ext = m_extensions.at(it.value());
    const bool eligible = requirePlayback ? ext.isEligibleForPlayback() : (ext.valid && ext.enabled);
    if (eligible) {
        const QString uri = MediaRef{ext.id, key}.toUri();
        if (uri.isEmpty()) {
            return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                    QStringLiteral("Listing key cannot be represented as a media URI.")};
        }
        return {ServiceRouteResult::Status::Routed, ext.id, connectionId, service, uri, {}, {}};
    }
    const bool disabled = requirePlayback ? ext.isDisabledPlaybackProvider() : (ext.valid && !ext.enabled);
    if (disabled) {
        const QString displayName = ext.name.isEmpty() ? ext.id : ext.name;
        return {ServiceRouteResult::Status::ExtensionDisabled, ext.id, connectionId, service, {}, {ext.id},
                QStringLiteral("Enable extension %1 to play this item.").arg(displayName)};
    }
    return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
            QStringLiteral("Extension %1 does not provide media playback.").arg(ext.id)};
}

ServiceRouteResult ServiceRoutingTable::routePublicListing(const QString &service, const QString &key) const
{
    return routePublicListingImpl(service, key, true);
}

ServiceRouteResult ServiceRoutingTable::routePublicListingImpl(
    const QString &service, const QString &key, bool requirePlayback) const
{
    if (service.isEmpty() || key.isEmpty()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                QStringLiteral("Listing is missing a service or item key.")};
    }

    const auto &eligibleMap = requirePlayback ? m_eligibleByService : m_actionEligibleByService;
    const auto eligibleIt = eligibleMap.constFind(service);
    if (eligibleIt != eligibleMap.cend() && !eligibleIt.value().isEmpty()) {
        const auto &indices = eligibleIt.value();
        if (indices.size() == 1) {
            return routeToSpecificExtension(m_extensions.at(indices.first()).id, service, key, {}, requirePlayback);
        }

        // Multiple eligible providers: operator setting first, then unique primary declarer.
        const QString preferred = m_preferredRoutes.value(service);
        if (!preferred.isEmpty()) {
            for (const qsizetype idx : indices) {
                if (m_extensions.at(idx).id == preferred)
                    return routeToSpecificExtension(preferred, service, key, {}, requirePlayback);
            }
        }

        QString primaryExt;
        int primaryCount = 0;
        QStringList candidates;
        candidates.reserve(indices.size());
        for (const qsizetype idx : indices) {
            const auto &ext = m_extensions.at(idx);
            candidates.append(ext.id);
            if (ext.primaryService() == service) {
                primaryExt = ext.id;
                ++primaryCount;
            }
        }
        if (primaryCount == 1)
            return routeToSpecificExtension(primaryExt, service, key, {}, requirePlayback);

        return {ServiceRouteResult::Status::Ambiguous, {}, {}, service, {}, candidates,
                QStringLiteral("Several enabled extensions provide %1.").arg(service)};
    }

    const auto &disabledMap = requirePlayback ? m_disabledByService : m_actionDisabledByService;
    const auto disabledIt = disabledMap.constFind(service);
    if (disabledIt != disabledMap.cend() && !disabledIt.value().isEmpty()) {
        const auto &indices = disabledIt.value();
        QStringList disabledIds;
        disabledIds.reserve(indices.size());
        for (const qsizetype idx : indices)
            disabledIds.append(m_extensions.at(idx).id);
        const auto &first = m_extensions.at(indices.first());
        const QString displayName = first.name.isEmpty() ? first.id : first.name;
        const QString msg = indices.size() == 1
            ? QStringLiteral("Enable extension %1 to play %2 items.").arg(displayName, service)
            : QStringLiteral("Enable an extension for %1 to play this item.").arg(service);
        return {ServiceRouteResult::Status::ExtensionDisabled, first.id, {}, service, {}, disabledIds, msg};
    }

    return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
            QStringLiteral("No installed extension provides playback for %1.").arg(service)};
}

ServiceRouteResult ServiceRoutingTable::routeAccountListing(
    const QString &service, const QString &key, const QString &owningExtensionId,
    const QString &owningAccountId, const QString &instance, const QString &savedAccountPin) const
{
    return routeAccountListingImpl(service, key, owningExtensionId, owningAccountId, instance, true, savedAccountPin);
}

ServiceRouteResult ServiceRoutingTable::routeAccountListingImpl(
    const QString &service, const QString &key, const QString &owningExtensionId,
    const QString &owningAccountId, const QString &instance, bool requirePlayback,
    const QString &savedAccountPin) const
{
    if (key.isEmpty()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                QStringLiteral("Listing is missing an item key.")};
    }

    QString resolvedExt;
    QString resolvedAccount;
    if (!owningExtensionId.isEmpty() || !owningAccountId.isEmpty()) {
        if (owningExtensionId.isEmpty() || owningAccountId.isEmpty()) {
            return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                    QStringLiteral("Account listing is missing ownership details.")};
        }
        if (!instance.isEmpty()) {
            const auto parsed = parseAccountInstance(instance);
            if (!parsed || parsed->first != owningExtensionId || parsed->second != owningAccountId) {
                return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                        QStringLiteral("Account listing ownership does not match its instance.")};
            }
        }
        resolvedExt = owningExtensionId;
        resolvedAccount = owningAccountId;
    } else if (!service.isEmpty() && instance == service + QLatin1String("/media/recording/recording")) {
        resolvedExt = service;
        resolvedAccount = QStringLiteral("media");
    } else {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                QStringLiteral("Account listing is missing an owning extension or account.")};
    }

    const auto it = m_extensionIndex.constFind(resolvedExt);
    if (it == m_extensionIndex.cend()) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                QStringLiteral("Owning extension %1 is not installed.").arg(resolvedExt)};
    }
    const auto &ext = m_extensions.at(it.value());
    const bool disabled = requirePlayback ? ext.isDisabledPlaybackProvider() : (ext.valid && !ext.enabled);
    if (disabled) {
        const QString displayName = ext.name.isEmpty() ? ext.id : ext.name;
        return {ServiceRouteResult::Status::ExtensionDisabled, ext.id, resolvedAccount, service, {}, {ext.id},
                QStringLiteral("Enable extension %1 to play this item.").arg(displayName)};
    }
    const bool eligible = requirePlayback ? ext.isEligibleForPlayback() : (ext.valid && ext.enabled);
    if (!eligible) {
        return {ServiceRouteResult::Status::NoProvider, {}, {}, service, {}, {},
                QStringLiteral("Extension %1 does not provide media playback.").arg(ext.id)};
    }

    const QString displayName = ext.name.isEmpty() ? ext.id : ext.name;
    // Profile-wide legacy extension media observations carry the sentinel account "media"
    // with service == extensionId and instance "<extensionId>/media/recording/recording".
    const bool isLegacyMediaSentinel = resolvedAccount == QLatin1String("media")
        && service == ext.id
        && (instance.isEmpty() || instance == ext.id + QLatin1String("/media/recording/recording"));
    const bool isExtensionOwned = resolvedAccount == ExtensionCatalogue::extensionOwnerAccountToken;

    if ((isExtensionOwned || isLegacyMediaSentinel) && !ext.hasAccountConnections()) {
        if (!savedAccountPin.isEmpty()) {
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Sign in to the owning account in %1 to play this item.").arg(displayName)};
        }
        return routeToSpecificExtension(ext.id, service, key, {}, requirePlayback);
    }

    if (isLegacyMediaSentinel || isExtensionOwned) {
        if (!savedAccountPin.isEmpty()) {
            if (savedAccountPin == ExtensionCatalogue::extensionOwnerAccountToken) {
                return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                        QStringLiteral("Invalid extension account pin.")};
            }
            if (m_connectionStorage == ConnectionStorage::Loading) {
                return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, {}, service, {}, {ext.id},
                        QStringLiteral("Waiting for accounts to load")};
            }
            if (m_connectionStorage == ConnectionStorage::Unavailable) {
                return {ServiceRouteResult::Status::NoProvider, ext.id, {}, service, {}, {ext.id},
                        QStringLiteral("Extension account storage is unavailable.")};
            }
            if (ext.usesConnections) {
                if (const auto active = connectionForAccountPin(ext.id, savedAccountPin)) {
                    return routeToSpecificExtension(ext.id, service, key, *active, requirePlayback);
                }
            }
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, savedAccountPin, service, {}, {ext.id},
                    QStringLiteral("Sign in to the owning account in %1 to play this item.").arg(displayName)};
        }
        if (!ext.usesConnections) {
            return {ServiceRouteResult::Status::NoProvider, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("No account is available to play this item in %1.").arg(displayName)};
        }
        if (m_connectionStorage == ConnectionStorage::Loading) {
            return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Waiting for accounts to load")};
        }
        if (m_connectionStorage == ConnectionStorage::Unavailable) {
            return {ServiceRouteResult::Status::NoProvider, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Extension account storage is unavailable.")};
        }
        if (ext.activeConnectionId.isEmpty()) {
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Sign in to %1 to play this item.").arg(displayName)};
        }
        const auto accounts = ext.eligibleAccounts();
        if (accounts.size() == 1) {
            return routeToSpecificExtension(ext.id, service, key, ext.activeConnectionId, requirePlayback);
        }
        if (accounts.size() > 1) {
            return {ServiceRouteResult::Status::ChooseAccount, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Choose an account in %1 to play this item.").arg(displayName)};
        }
        return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                QStringLiteral("Sign in to %1 to play this item.").arg(displayName)};
    }

    if (m_connectionStorage == ConnectionStorage::Loading) {
        return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, resolvedAccount, service, {}, {ext.id},
                QStringLiteral("Waiting for accounts to load")};
    }
    if (m_connectionStorage == ConnectionStorage::Unavailable) {
        return {ServiceRouteResult::Status::NoProvider, ext.id, resolvedAccount, service, {}, {ext.id},
                QStringLiteral("Extension account storage is unavailable.")};
    }
    if (!ext.usesConnections || ext.activeConnectionId.isEmpty()) {
        return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, resolvedAccount, service, {}, {ext.id},
                QStringLiteral("Sign in to the owning account in %1 to play this item.").arg(displayName)};
    }
    const bool accountMatches = !ext.activeAccountId.isEmpty()
        && (resolvedAccount == ext.activeAccountId || ext.activeAccountConnectionIds.contains(resolvedAccount));
    if (!accountMatches) {
        return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, resolvedAccount, service, {}, {ext.id},
                QStringLiteral("Sign in to the owning account in %1 to play this item.").arg(displayName)};
    }
    return routeToSpecificExtension(ext.id, service, key, ext.activeConnectionId, requirePlayback);
}

std::optional<QString> ServiceRoutingTable::connectionForAccountPin(const QString &extensionId, const QString &pin) const
{
    if (pin.isEmpty()) return QString{};
    if (pin == ExtensionCatalogue::extensionOwnerAccountToken) return std::nullopt;
    const auto it = m_extensionIndex.constFind(extensionId);
    if (it == m_extensionIndex.cend()) return std::nullopt;
    const auto &ext = m_extensions.at(it.value());
    if (!ext.enabled || ext.activeConnectionId.isEmpty()) return std::nullopt;
    const auto account = ext.accountPinsByConnection.value(pin, pin);
    if (ext.activeConnectionId != pin && ext.activeAccountId != account
        && !ext.activeAccountConnectionIds.contains(pin)) return std::nullopt;
    return ext.activeConnectionId;
}

ServiceRouteResult ServiceRoutingTable::routeTrack(const Track &track, TrackUse use) const
{
    using Status = ServiceRouteResult::Status;
    const bool requirePlayback = use == TrackUse::Playback;
    if (track.localFile) return {Status::Routed, {}, {}, {}, track.path, {}, {}};
    if (!track.extensionListingError.isEmpty())
        return {Status::NoProvider, {}, {}, {}, {}, {}, track.extensionListingError};
    if (track.extensionConnectionId == ExtensionCatalogue::extensionOwnerAccountToken) {
        return {Status::AccountNotSignedIn, {}, {}, {}, {}, {},
                QStringLiteral("Invalid extension account pin.")};
    }
    auto ref = MediaRef::fromUri(track.path);
    ServiceRouteResult route;
    bool handledListing = false;
    if (track.extensionListing) {
        const auto &listing = *track.extensionListing;
        if (!listing.accountScoped) {
            route = routePublicListingImpl(listing.service, listing.key, requirePlayback);
            handledListing = true;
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
        const auto service = ext ? ext->primaryService() : QString{};
        route = routeToSpecificExtension(ref->extensionId, service, ref->item, {}, requirePlayback);
        if (route.status == Status::Routed && !track.extensionConnectionId.isEmpty()) {
            if (m_connectionStorage == ConnectionStorage::Loading)
                return {Status::ConnectionsLoading, ref->extensionId, {}, service, {}, {},
                        QStringLiteral("Waiting for accounts to load")};
            if (m_connectionStorage == ConnectionStorage::Unavailable)
                return {Status::NoProvider, ref->extensionId, {}, service, {}, {},
                        QStringLiteral("Extension account storage is unavailable.")};
            if (ext && ext->usesConnections) {
                if (const auto active = connectionForAccountPin(ref->extensionId, track.extensionConnectionId)) {
                    route.connectionId = *active;
                    return route;
                }
            }
            return {Status::AccountNotSignedIn, ref->extensionId, {}, service, {}, {},
                    QStringLiteral("Sign in to the owning account to play this item.")};
        }
    }
    if (route.status == Status::Routed && requirePlayback) {
        if (const auto ext = extension(route.extensionId);
            ext && ext->usesConnections && ext->activeConnectionId.isEmpty()) {
            if (m_connectionStorage == ConnectionStorage::Loading) {
                return {Status::ConnectionsLoading, ext->id, {}, route.service, {}, {ext->id},
                        QStringLiteral("Waiting for accounts to load")};
            }
            if (m_connectionStorage == ConnectionStorage::Unavailable) {
                return {Status::NoProvider, ext->id, {}, route.service, {}, {ext->id},
                        QStringLiteral("Extension account storage is unavailable.")};
            }
            const QString displayName = ext->name.isEmpty() ? ext->id : ext->name;
            return {Status::AccountNotSignedIn, ext->id, {}, route.service, {}, {ext->id},
                    QStringLiteral("Sign in to %1 to play this item.").arg(displayName)};
        }
    }
    return route;
}

QString ServiceRoutingTable::playbackWaitReason(const Track &track, const ServiceRouteResult &route) const
{
    Q_UNUSED(track);
    if (route.status == ServiceRouteResult::Status::ConnectionsLoading) return route.message;
    if (route.status != ServiceRouteResult::Status::Routed) return {};
    const auto it = m_extensionIndex.constFind(route.extensionId);
    if (it == m_extensionIndex.cend()) return {};
    const auto &ext = m_extensions.at(it.value());
    if (m_connectionStorage == ConnectionStorage::Loading && (ext.reportsPlayback || ext.usesConnections))
        return QStringLiteral("Waiting for accounts to load");
    return {};
}

QString ServiceRoutingTable::artworkConnection(const ServiceRouteResult &route) const
{
    if (route.status != ServiceRouteResult::Status::Routed) return {};
    if (!route.connectionId.isEmpty()) return route.connectionId;
    const auto it = m_extensionIndex.constFind(route.extensionId);
    return it == m_extensionIndex.cend() ? QString{} : m_extensions.at(it.value()).activeConnectionId;
}

std::optional<ExtensionRouteEntry> ServiceRoutingTable::extension(const QString &extensionId) const
{
    const auto it = m_extensionIndex.constFind(extensionId);
    if (it == m_extensionIndex.cend()) return std::nullopt;
    return m_extensions.at(it.value());
}

QString ServiceRoutingTable::primaryService(const QString &extensionId) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->primaryService() : QString{};
}

QStringList ServiceRoutingTable::declaredServices(const QString &extensionId) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->services : QStringList{};
}

std::optional<ExtensionServiceItem> ServiceRoutingTable::serviceItem(
    const QString &extensionId, QStringView subjectKind) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->serviceItemFor(subjectKind) : std::nullopt;
}

std::optional<ExtensionServiceItem> ServiceRoutingTable::playableServiceItem(const QString &extensionId) const
{
    const auto ext = extension(extensionId);
    return ext ? ext->playableServiceItem() : std::nullopt;
}

QVector<ExtensionRouteEntry> ServiceRoutingTable::eligibleProviders(const QString &service) const
{
    QVector<ExtensionRouteEntry> out;
    const auto it = m_eligibleByService.constFind(service);
    if (it == m_eligibleByService.cend()) return out;
    out.reserve(it.value().size());
    for (const qsizetype idx : it.value()) out.append(m_extensions.at(idx));
    return out;
}

QString ServiceRoutingTable::preferredExtension(const QString &service) const
{
    return m_preferredRoutes.value(service);
}

DerivedPlaybackRefs ServiceRoutingTable::derivePlaybackRefs(const QString &extensionId, const QString &itemKey) const
{
    const auto ext = extension(extensionId);
    const auto playable = ext ? ext->playableServiceItem() : std::nullopt;
    const QString primary = ext ? ext->primaryService() : QString{};
    ExtensionCatalogue::Reference subjectRef;
    if (playable && !playable->service.isEmpty() && !playable->item.isEmpty()) {
        subjectRef = {playable->service, playable->item, itemKey};
    } else if (!primary.isEmpty()) {
        subjectRef = {primary, QStringLiteral("recording"), itemKey};
    } else {
        subjectRef = {extensionId, QStringLiteral("recording"), itemKey};
    }
    const QString listingService = !primary.isEmpty() ? primary : subjectRef.service;
    const ExtensionCatalogue::Reference listingRef{listingService, subjectRef.item, itemKey};
    return {std::move(subjectRef), std::move(listingRef)};
}

bool ServiceRoutingTable::operator==(const ServiceRoutingTable &other) const
{
    return m_connectionStorage == other.m_connectionStorage
        && m_extensions == other.m_extensions && m_preferredRoutes == other.m_preferredRoutes;
}

std::optional<ExtensionTrackOwnerKey> extensionTrackOwnerKey(
    const Track &track,
    const ServiceRoutingTable *routing,
    const ServiceRouteResult *resolvedRoute)
{
    using ExtensionCatalogue::ObservationScope;
    using ExtensionCatalogue::extensionOwnerAccountToken;
    if (!track.hasServiceSource()) return std::nullopt;

    std::optional<ServiceRouteResult> computedRoute;
    const ServiceRouteResult *route = resolvedRoute;
    if (!route && routing) {
        computedRoute = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        route = &*computedRoute;
    }

    std::optional<MediaRef> ref;
    if (route && route->status == ServiceRouteResult::Status::Routed && !route->uri.isEmpty()) {
        ref = MediaRef::fromUri(route->uri);
    }
    if (!ref) ref = MediaRef::fromUri(track.path);
    if (!ref && track.extensionListing && !track.extensionListing->ownerExtension.isEmpty()
        && !track.extensionListing->key.isEmpty()) {
        ref = MediaRef{track.extensionListing->ownerExtension, track.extensionListing->key};
    }
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return std::nullopt;

    const QString uri = ref->toUri();
    const QString extId = ref->extensionId;

    if (track.extensionListing && !track.extensionListing->accountScoped) {
        return ExtensionTrackOwnerKey{uri, ObservationScope::Public, extId, {}};
    }

    const auto normalizeAccount = [&](const QString &raw) -> QString {
        if (routing && !raw.isEmpty() && raw != extensionOwnerAccountToken && raw != QLatin1String("media")) {
            if (const auto active = routing->connectionForAccountPin(extId, raw); active && !active->isEmpty())
                return *active;
        }
        return raw;
    };

    QString account;
    if (!track.extensionConnectionId.isEmpty()) {
        if (track.extensionConnectionId == extensionOwnerAccountToken) return std::nullopt;
        account = normalizeAccount(track.extensionConnectionId);
    } else if (track.extensionListing && track.extensionListing->accountScoped) {
        const QString ownerAcct = track.extensionListing->ownerAccount;
        const bool isSentinel = ownerAcct.isEmpty() || ownerAcct == QLatin1String("media")
            || ownerAcct == extensionOwnerAccountToken;
        if (!isSentinel) {
            account = normalizeAccount(ownerAcct);
        } else if (route && route->status == ServiceRouteResult::Status::Routed && !route->connectionId.isEmpty()) {
            account = route->connectionId;
        } else if (routing) {
            const auto ext = routing->extension(extId);
            if (!ext || !ext->hasAccountConnections()) {
                account = QString(extensionOwnerAccountToken);
            } else {
                account = ownerAcct.isEmpty() ? QStringLiteral("media") : ownerAcct;
            }
        } else {
            account = ownerAcct.isEmpty() ? QString(extensionOwnerAccountToken) : ownerAcct;
        }
    } else if (route && route->status == ServiceRouteResult::Status::Routed && !route->connectionId.isEmpty()) {
        account = route->connectionId;
    } else if (routing) {
        const auto ext = routing->extension(extId);
        if (ext && ext->hasAccountConnections()) {
            if (ext->activeConnectionId.isEmpty()) return std::nullopt;
            account = ext->activeConnectionId;
        } else {
            account = QString(extensionOwnerAccountToken);
        }
    } else {
        return std::nullopt;
    }

    if (account.isEmpty()) return std::nullopt;
    return ExtensionTrackOwnerKey{uri, ObservationScope::Account, extId, account};
}

QString trackFlagCacheKey(const Track &track, const ServiceRoutingTable *routing)
{
    if (!track.hasServiceSource()) return track.path;
    if (const auto owner = extensionTrackOwnerKey(track, routing); owner && owner->valid())
        return owner->cacheKey();
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        return QStringLiteral("ext-rec|") + track.localCatalogue->recording + QLatin1Char('|') + track.path;
    }
    return track.path;
}

QString extensionAlbumCacheKey(const ExtensionTrackOwnerKey &owner, const QString &albumKey)
{
    const QString scopeTag = owner.isPublic() ? QStringLiteral("0") : QStringLiteral("1");
    return QStringLiteral("ext-alb|") + scopeTag + QLatin1Char('|') + owner.extension
        + QLatin1Char('|') + (owner.isPublic() ? QString{} : owner.account)
        + QLatin1Char('|') + albumKey;
}

bool isEffectivePublicCatalogueSource(
    const ServiceRoutingTable &routing,
    const QString &extensionId,
    const ExtensionCatalogue::Source &source)
{
    if (source.reportedScope != ExtensionCatalogue::ReportedScope::Public) return false;
    const auto ext = routing.extension(extensionId);
    if (!ext || !ext->services.contains(source.ref.service)) return false;
    return muzaiten::musicdata::matchesRegisteredServiceKey(
        source.ref.service.toStdString(),
        source.ref.item.toStdString(),
        source.ref.key.toStdString());
}

namespace {
bool recordingHasPersonalAnnotations(const muzaiten::domain::CoreStore &core,
                                     const std::string &listener,
                                     const std::string &recordingId)
{
    using namespace muzaiten::domain;
    if (listener.empty() || recordingId.empty()) return false;
    const std::array subjects{recordingId};
    if (const auto views = core.personalViews(listener, subjects); views && !views->empty()) {
        const auto &v = views->front();
        if (v.active.state != PersonalState::Unobserved
            || v.preference.state != PersonalState::Unobserved) {
            return true;
        }
    }
    for (const auto key : {RadioAnnotation::NeverRadio, RadioAnnotation::NoLearn, RadioAnnotation::ContentPin}) {
        if (const auto ann = core.groupedAnnotations(listener, recordingId, radioAnnotationKind(key));
            ann && !ann->heads.empty()) {
            return true;
        }
    }
    return false;
}
} // namespace

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const Track &track)
{
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;

    ExtensionObservationMatch match;
    if (!track.extensionListingId.isEmpty()) {
        const std::string listingId = track.extensionListingId.toStdString();
        const auto held = core.find(listingId);
        if (held && *held && (*held)->kind == "listing") {
            try {
                const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                const auto storedScope = muzaiten::musicdata::textMember(body, "scope");
                const bool trackExplicitPublic = track.extensionListing && !track.extensionListing->accountScoped;
                const bool trackExplicitAccount = (track.extensionListing && track.extensionListing->accountScoped)
                    || !track.extensionConnectionId.isEmpty();

                if (storedScope == "public") {
                    if (!trackExplicitAccount) {
                        const auto rec = core.recordingForHeldListing(listingId);
                        if (rec && *rec && !(*rec)->empty()) {
                            match.recordingId = **rec;
                            match.listingId = listingId;
                            match.scope = ObservationScope::Public;
                            match.fromHeldListing = true;
                            return match;
                        }
                    }
                } else if (storedScope == "account") {
                    // A held account-scoped listing is never accepted as public.
                    if (!trackExplicitPublic) {
                        QString storedExt;
                        QString storedAcct;
                        if (const auto owner = core.listingObservationOwner(listingId); owner && *owner) {
                            storedExt = QString::fromStdString((*owner)->extension);
                            storedAcct = QString::fromStdString((*owner)->account);
                        }
                        if (storedExt.isEmpty() || storedAcct.isEmpty()) {
                            const QString inst = QString::fromStdString(std::string(muzaiten::musicdata::textMember(body, "instance")));
                            if (const auto parsed = parseAccountInstance(inst)) {
                                storedExt = parsed->first;
                                storedAcct = parsed->second;
                            }
                        }
                        const auto accountMatchesPin = [&](const QString &pin) -> bool {
                            if (pin.isEmpty() || pin == extensionOwnerAccountToken) return false;
                            if (storedAcct == pin) return true;
                            if (const auto active = routing.connectionForAccountPin(storedExt, pin)) {
                                if (storedAcct == QLatin1String("media") || storedAcct == extensionOwnerAccountToken)
                                    return true;
                                if (storedAcct == *active) return true;
                                if (const auto ext = routing.extension(storedExt)) {
                                    if (storedAcct == ext->activeAccountId
                                        || ext->activeAccountConnectionIds.contains(storedAcct)) {
                                        return true;
                                    }
                                }
                            }
                            return false;
                        };
                        bool ownerAuthorized = false;
                        if (!storedExt.isEmpty() && !storedAcct.isEmpty()) {
                            if (!track.extensionConnectionId.isEmpty()) {
                                ownerAuthorized = accountMatchesPin(track.extensionConnectionId);
                            } else if (track.extensionListing && track.extensionListing->accountScoped
                                       && !track.extensionListing->ownerAccount.isEmpty()) {
                                ownerAuthorized = (track.extensionListing->ownerAccount == storedAcct)
                                    || accountMatchesPin(track.extensionListing->ownerAccount);
                            } else {
                                const auto ext = routing.extension(storedExt);
                                if (storedAcct == extensionOwnerAccountToken || storedAcct == QLatin1String("media")) {
                                    ownerAuthorized = !ext || !ext->hasAccountConnections()
                                        || (!ext->activeConnectionId.isEmpty() && ext->eligibleAccounts().size() == 1);
                                } else {
                                    ownerAuthorized = routing.connectionForAccountPin(storedExt, storedAcct).has_value();
                                }
                            }
                        }
                        if (ownerAuthorized) {
                            const auto rec = core.recordingForHeldListing(listingId);
                            if (rec && *rec && !(*rec)->empty()) {
                                match.recordingId = **rec;
                                match.listingId = listingId;
                                match.scope = ObservationScope::Account;
                                match.account = storedAcct;
                                match.fromHeldListing = true;
                                return match;
                            }
                        }
                    }
                }
            } catch (const muzaiten::musicdata::CodecError &) {
            }
        }
    }

    auto ref = MediaRef::fromUri(track.path);
    if (!ref && track.extensionListing) {
        const auto route = routing.routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed)
            ref = MediaRef::fromUri(route.uri);
    }
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return match;

    const auto ext = routing.extension(ref->extensionId);
    const auto refs = routing.derivePlaybackRefs(ref->extensionId, ref->item);

    const auto tryPair = [&](const ObservationIdentity &subjectCoord,
                             const ObservationIdentity &listingCoord,
                             ExtensionObservationMatch &out) -> bool {
        out = {};
        if (!subjectCoord.valid()) return false;
        const auto recRes = core.observationIdentity(subjectCoord);
        if (!recRes) {
            if (recRes.error().detail == "observation_identity_collision") {
                out.collisionRefused = true;
                return true;
            }
            return false;
        }
        if (!*recRes || (*recRes)->empty()) return false;
        out.recordingId = **recRes;
        out.scope = subjectCoord.scope;
        out.account = subjectCoord.account;
        if (listingCoord.valid()) {
            const auto lstRes = core.observationIdentity(listingCoord);
            if (!lstRes && lstRes.error().detail == "observation_identity_collision") {
                out = {};
                out.collisionRefused = true;
                return true;
            }
            if (lstRes && *lstRes) out.listingId = **lstRes;
        }
        return true;
    };

    const bool explicitPublicListing = track.extensionListing && !track.extensionListing->accountScoped;
    const bool explicitAccountListing = track.extensionListing && track.extensionListing->accountScoped;
    const bool explicitAccount = explicitAccountListing || !track.extensionConnectionId.isEmpty();
    const bool publicEligible = !explicitAccount && ext
        && ext->services.contains(refs.subjectRef.service)
        && muzaiten::musicdata::matchesRegisteredServiceKey(
            refs.subjectRef.service.toStdString(),
            refs.subjectRef.item.toStdString(),
            refs.subjectRef.key.toStdString());

    // An explicitly public track resolves strictly in the public lane and never falls back to account data.
    if (explicitPublicListing) {
        if (publicEligible) {
            (void)tryPair(ObservationIdentity::publicCoordinate(refs.subjectRef, RecordKind::Recording),
                          ObservationIdentity::publicCoordinate(refs.listingRef, RecordKind::Listing),
                          match);
        }
        return match;
    }

    QStringList authorizedAccounts;
    bool allowLegacyMedia = false;
    if (!track.extensionConnectionId.isEmpty()) {
        if (track.extensionConnectionId == extensionOwnerAccountToken) return match;
        if (const auto active = routing.connectionForAccountPin(ref->extensionId, track.extensionConnectionId)) {
            if (!active->isEmpty()) authorizedAccounts.append(*active);
            if (!authorizedAccounts.contains(track.extensionConnectionId))
                authorizedAccounts.append(track.extensionConnectionId);
            if (ext) {
                for (const QString &connId : ext->activeAccountConnectionIds) {
                    if (!connId.isEmpty() && !authorizedAccounts.contains(connId))
                        authorizedAccounts.append(connId);
                }
            }
            const bool isLegacyListing = explicitAccountListing
                && (track.extensionListing->ownerAccount.isEmpty()
                    || track.extensionListing->ownerAccount == QLatin1String("media")
                    || track.extensionListing->ownerAccount == extensionOwnerAccountToken);
            allowLegacyMedia = isLegacyListing || !ext || ext->eligibleAccounts().size() <= 1;
        } else {
            return match;
        }
    } else if (explicitAccountListing && !track.extensionListing->ownerAccount.isEmpty()
               && track.extensionListing->ownerAccount != QLatin1String("media")
               && track.extensionListing->ownerAccount != extensionOwnerAccountToken) {
        if (const auto active = routing.connectionForAccountPin(ref->extensionId, track.extensionListing->ownerAccount)) {
            if (!active->isEmpty()) authorizedAccounts.append(*active);
            if (!authorizedAccounts.contains(track.extensionListing->ownerAccount))
                authorizedAccounts.append(track.extensionListing->ownerAccount);
            if (ext) {
                for (const QString &connId : ext->activeAccountConnectionIds) {
                    if (!connId.isEmpty() && !authorizedAccounts.contains(connId))
                        authorizedAccounts.append(connId);
                }
            }
        } else {
            return match;
        }
    } else if (ext && ext->hasAccountConnections()) {
        if (!ext->activeConnectionId.isEmpty()) {
            authorizedAccounts.append(ext->activeConnectionId);
            for (const QString &connId : ext->activeAccountConnectionIds) {
                if (!connId.isEmpty() && !authorizedAccounts.contains(connId))
                    authorizedAccounts.append(connId);
            }
            if (ext->eligibleAccounts().size() == 1)
                allowLegacyMedia = true;
        }
    } else {
        authorizedAccounts.append(QString(extensionOwnerAccountToken));
        allowLegacyMedia = true;
    }

    ExtensionObservationMatch accountMatch;
    for (const QString &account : authorizedAccounts) {
        if (tryPair(ObservationIdentity::accountCoordinate(ref->extensionId, account, refs.subjectRef, RecordKind::Recording),
                    ObservationIdentity::accountCoordinate(ref->extensionId, account, refs.listingRef, RecordKind::Listing),
                    accountMatch)) {
            break;
        }
    }
    if (accountMatch.collisionRefused) return accountMatch;

    ExtensionObservationMatch legacyMatch;
    if (allowLegacyMedia) {
        const Reference legacyRef{ref->extensionId, QStringLiteral("recording"), ref->item};
        (void)tryPair(ObservationIdentity::accountCoordinate(ref->extensionId, QStringLiteral("media"), legacyRef, RecordKind::Recording),
                      ObservationIdentity::accountCoordinate(ref->extensionId, QStringLiteral("media"), legacyRef, RecordKind::Listing),
                      legacyMatch);
        if (legacyMatch.collisionRefused) return legacyMatch;
    }

    if (accountMatch.found() && legacyMatch.found() && accountMatch.recordingId != legacyMatch.recordingId) {
        // Never prefer an unannotated fresher coordinate over an authorized held legacy pair carrying annotations.
        if (const auto install = core.installation(); install && !install->listener.empty()) {
            const bool legacyAnnotated = recordingHasPersonalAnnotations(core, install->listener, legacyMatch.recordingId);
            const bool accountAnnotated = recordingHasPersonalAnnotations(core, install->listener, accountMatch.recordingId);
            if (legacyAnnotated && !accountAnnotated) return legacyMatch;
        }
    }
    if (accountMatch.found()) return accountMatch;
    if (legacyMatch.found()) return legacyMatch;

    if (!explicitAccount && publicEligible) {
        (void)tryPair(ObservationIdentity::publicCoordinate(refs.subjectRef, RecordKind::Recording),
                      ObservationIdentity::publicCoordinate(refs.listingRef, RecordKind::Listing),
                      match);
    }
    return match;
}

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const MediaRef &ref,
    const QString &connectionPin)
{
    Track stub;
    stub.path = ref.toUri();
    stub.extensionConnectionId = connectionPin;
    return resolveExtensionObservation(core, routing, stub);
}

std::optional<std::string> resolveCatalogueItemObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const ExtensionCatalogue::Session &session,
    const ExtensionCatalogue::Item &item,
    muzaiten::musicdata::RecordKind recordKind,
    bool *collisionRefused)
{
    using namespace ExtensionCatalogue;
    if (collisionRefused) *collisionRefused = false;
    const auto lookup = [&](const ObservationIdentity &coord) -> std::optional<std::string> {
        if (!coord.valid()) return std::nullopt;
        const auto res = core.observationIdentity(coord);
        if (!res) {
            if (res.error().detail == "observation_identity_collision" && collisionRefused)
                *collisionRefused = true;
            return std::nullopt;
        }
        return *res;
    };

    const auto ext = routing.extension(session.extension);
    const bool effectivePublic = isEffectivePublicCatalogueSource(routing, session.extension, item.source);
    if (effectivePublic) {
        if (auto found = lookup(ObservationIdentity::publicCoordinate(item.source.ref, recordKind)))
            return found;
        if (collisionRefused && *collisionRefused) return std::nullopt;
        if (recordKind == muzaiten::musicdata::RecordKind::Recording && !item.source.ref.key.isEmpty()) {
            Track pubStub;
            pubStub.path = MediaRef{session.extension, item.source.ref.key}.toUri();
            pubStub.extensionListing = TrackListingIdentity{
                .service = item.source.ref.service,
                .key = item.source.ref.key,
                .ownerExtension = {},
                .ownerAccount = {},
                .instance = {},
                .accountScoped = false,
            };
            const auto playback = resolveExtensionObservation(core, routing, pubStub);
            if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
            if (playback.found()) return playback.recordingId;
        }
        return std::nullopt;
    }

    if (!session.connection.id.isEmpty() && session.connection.id != extensionOwnerAccountToken) {
        if (auto found = lookup(ObservationIdentity::accountCoordinate(
                session.extension, session.connection.id, item.source.ref, recordKind)))
            return found;
        if (collisionRefused && *collisionRefused) return std::nullopt;
        if (ext && ext->activeConnectionId == session.connection.id) {
            for (const QString &connId : ext->activeAccountConnectionIds) {
                if (connId.isEmpty() || connId == session.connection.id) continue;
                if (auto found = lookup(ObservationIdentity::accountCoordinate(
                        session.extension, connId, item.source.ref, recordKind)))
                    return found;
                if (collisionRefused && *collisionRefused) return std::nullopt;
            }
        }
    }

    if (recordKind == muzaiten::musicdata::RecordKind::Recording && !item.source.ref.key.isEmpty()) {
        const auto playback = resolveExtensionObservation(
            core, routing, MediaRef{session.extension, item.source.ref.key}, session.connection.id);
        if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
        if (playback.found()) return playback.recordingId;
    }
    return std::nullopt;
}
