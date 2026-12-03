#include "extensions/ServiceRouting.h"
#include "core/Track.h"
#include "domain/CoreStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"

#include <QSet>
#include <algorithm>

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

    if (isExtensionOwned && !ext.hasAccountConnections()) {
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

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const Track &track)
{
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;

    ExtensionObservationMatch match;
    if (!track.extensionListingId.isEmpty()) {
        const auto rec = core.recordingForHeldListing(track.extensionListingId.toStdString());
        if (rec && *rec && !(*rec)->empty()) {
            match.recordingId = **rec;
            match.listingId = track.extensionListingId.toStdString();
            match.fromHeldListing = true;
            if (track.extensionListing) {
                if (!track.extensionListing->accountScoped) {
                    match.scope = ObservationScope::Public;
                } else {
                    match.scope = ObservationScope::Account;
                    match.account = !track.extensionListing->ownerAccount.isEmpty()
                        ? track.extensionListing->ownerAccount
                        : track.extensionConnectionId;
                }
            } else if (const auto held = core.find(match.listingId); held && *held) {
                try {
                    const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                    if (muzaiten::musicdata::textMember(body, "scope") == "public") {
                        match.scope = ObservationScope::Public;
                    } else {
                        match.scope = ObservationScope::Account;
                        if (const auto owner = core.listingObservationOwner(match.listingId); owner && *owner)
                            match.account = QString::fromStdString((*owner)->account);
                        else
                            match.account = track.extensionConnectionId;
                    }
                } catch (const muzaiten::musicdata::CodecError &) {
                }
            }
            return match;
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

    const auto tryPair = [&](const ObservationIdentity &subjectCoord, const ObservationIdentity &listingCoord) -> bool {
        if (!subjectCoord.valid()) return false;
        const auto recRes = core.observationIdentity(subjectCoord);
        if (!recRes) {
            if (recRes.error().detail == "observation_identity_collision") {
                match.collisionRefused = true;
                return true;
            }
            return false;
        }
        if (!*recRes || (*recRes)->empty()) return false;
        match.recordingId = **recRes;
        match.scope = subjectCoord.scope;
        match.account = subjectCoord.account;
        if (listingCoord.valid()) {
            const auto lstRes = core.observationIdentity(listingCoord);
            if (!lstRes && lstRes.error().detail == "observation_identity_collision") {
                match.recordingId.clear();
                match.scope.reset();
                match.account.clear();
                match.collisionRefused = true;
                return true;
            }
            if (lstRes && *lstRes) match.listingId = **lstRes;
        }
        return true;
    };

    const bool explicitAccountListing = track.extensionListing && track.extensionListing->accountScoped;
    const bool publicEligible = !explicitAccountListing && ext
        && ext->services.contains(refs.subjectRef.service)
        && muzaiten::musicdata::matchesRegisteredServiceKey(
            refs.subjectRef.service.toStdString(),
            refs.subjectRef.item.toStdString(),
            refs.subjectRef.key.toStdString());
    if (publicEligible && track.extensionConnectionId.isEmpty()) {
        if (tryPair(ObservationIdentity::publicCoordinate(refs.subjectRef, RecordKind::Recording),
                    ObservationIdentity::publicCoordinate(refs.listingRef, RecordKind::Listing))) {
            return match;
        }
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
            allowLegacyMedia = true;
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
    }

    for (const QString &account : authorizedAccounts) {
        if (tryPair(ObservationIdentity::accountCoordinate(ref->extensionId, account, refs.subjectRef, RecordKind::Recording),
                    ObservationIdentity::accountCoordinate(ref->extensionId, account, refs.listingRef, RecordKind::Listing))) {
            return match;
        }
    }

    if (publicEligible && !track.extensionConnectionId.isEmpty()) {
        if (tryPair(ObservationIdentity::publicCoordinate(refs.subjectRef, RecordKind::Recording),
                    ObservationIdentity::publicCoordinate(refs.listingRef, RecordKind::Listing))) {
            return match;
        }
    }

    // Legacy v29 media rows remain readable only when the active account is authorized by a saved pin or sole-account routing.
    if (allowLegacyMedia) {
        const Reference legacyRef{ref->extensionId, QStringLiteral("recording"), ref->item};
        if (tryPair(ObservationIdentity::accountCoordinate(ref->extensionId, QStringLiteral("media"), legacyRef, RecordKind::Recording),
                    ObservationIdentity::accountCoordinate(ref->extensionId, QStringLiteral("media"), legacyRef, RecordKind::Listing))) {
            return match;
        }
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
    if (item.source.reportedScope == ReportedScope::Public && ext
        && ext->services.contains(item.source.ref.service)
        && muzaiten::musicdata::matchesRegisteredServiceKey(
            item.source.ref.service.toStdString(),
            item.source.ref.item.toStdString(),
            item.source.ref.key.toStdString())) {
        if (auto found = lookup(ObservationIdentity::publicCoordinate(item.source.ref, recordKind)))
            return found;
        if (collisionRefused && *collisionRefused) return std::nullopt;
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
