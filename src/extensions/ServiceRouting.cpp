#include "extensions/ServiceRouting.h"
#include "core/Track.h"

#include <algorithm>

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
    const QString &owningAccountId, const QString &instance) const
{
    return routeAccountListingImpl(service, key, owningExtensionId, owningAccountId, instance, true);
}

ServiceRouteResult ServiceRoutingTable::routeAccountListingImpl(
    const QString &service, const QString &key, const QString &owningExtensionId,
    const QString &owningAccountId, const QString &instance, bool requirePlayback) const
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
    if (isLegacyMediaSentinel) {
        if (ext.usesConnections && m_connectionStorage == ConnectionStorage::Loading) {
            return {ServiceRouteResult::Status::ConnectionsLoading, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Waiting for accounts to load")};
        }
        if (ext.usesConnections && ext.activeConnectionId.isEmpty()) {
            return {ServiceRouteResult::Status::AccountNotSignedIn, ext.id, {}, service, {}, {ext.id},
                    QStringLiteral("Sign in to %1 to play this item.").arg(displayName)};
        }
        return routeToSpecificExtension(ext.id, service, key, {}, requirePlayback);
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
    auto ref = MediaRef::fromUri(track.path);
    ServiceRouteResult route;
    bool handledListing = false;
    if (track.extensionListing) {
        const auto &listing = *track.extensionListing;
        if (!listing.accountScoped) {
            route = routePublicListingImpl(listing.service, listing.key, requirePlayback);
            handledListing = true;
        } else {
            const bool legacyInstance = !listing.service.isEmpty()
                && listing.instance == listing.service + QLatin1String("/media/recording/recording");
            const bool legacy = (listing.ownerExtension.isEmpty() && listing.ownerAccount.isEmpty() && legacyInstance)
                || (!listing.service.isEmpty() && listing.ownerExtension == listing.service
                    && listing.ownerAccount == QLatin1String("media") && (listing.instance.isEmpty() || legacyInstance));
            if (!legacy || track.extensionConnectionId.isEmpty()) {
                route = routeAccountListingImpl(listing.service, listing.key, listing.ownerExtension,
                                                listing.ownerAccount, listing.instance, requirePlayback);
                handledListing = true;
            } else {
                ref = MediaRef{listing.service, listing.key};
            }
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

bool ServiceRoutingTable::operator==(const ServiceRoutingTable &other) const
{
    return m_connectionStorage == other.m_connectionStorage
        && m_extensions == other.m_extensions && m_preferredRoutes == other.m_preferredRoutes;
}
