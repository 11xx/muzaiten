#include "extensions/ServiceRouting.h"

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
    QHash<QString, QString> preferredRoutes)
{
    auto table = std::make_shared<ServiceRoutingTable>();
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
    }
    for (auto it = preferredRoutes.constBegin(); it != preferredRoutes.constEnd(); ++it) {
        const QString service = it.key().trimmed();
        const QString extId = it.value().trimmed();
        if (!service.isEmpty() && !extId.isEmpty())
            table->m_preferredRoutes.insert(service, extId);
    }
    return table;
}

ServiceRouteResult ServiceRoutingTable::routeToSpecificExtension(
    const QString &extensionId, const QString &service, const QString &key) const
{
    const auto it = m_extensionIndex.constFind(extensionId);
    if (it == m_extensionIndex.cend()) {
        return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {},
                QStringLiteral("Owning extension %1 is not installed.").arg(extensionId)};
    }
    const auto &ext = m_extensions.at(it.value());
    if (ext.isEligibleForPlayback()) {
        const QString uri = MediaRef{ext.id, key}.toUri();
        if (uri.isEmpty()) {
            return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {},
                    QStringLiteral("Listing key cannot be represented as a media URI.")};
        }
        return {ServiceRouteResult::Status::Routed, ext.id, service, uri, {}, {}};
    }
    if (ext.isDisabledPlaybackProvider()) {
        const QString displayName = ext.name.isEmpty() ? ext.id : ext.name;
        return {ServiceRouteResult::Status::ExtensionDisabled, ext.id, service, {}, {ext.id},
                QStringLiteral("Enable extension %1 to play this item.").arg(displayName)};
    }
    return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {},
            QStringLiteral("Extension %1 does not provide media playback.").arg(ext.id)};
}

ServiceRouteResult ServiceRoutingTable::routePublicListing(const QString &service, const QString &key) const
{
    if (service.isEmpty() || key.isEmpty()) {
        return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {},
                QStringLiteral("Listing is missing a service or item key.")};
    }

    const auto eligibleIt = m_eligibleByService.constFind(service);
    if (eligibleIt != m_eligibleByService.cend() && !eligibleIt.value().isEmpty()) {
        const auto &indices = eligibleIt.value();
        if (indices.size() == 1) {
            return routeToSpecificExtension(m_extensions.at(indices.first()).id, service, key);
        }

        // Multiple eligible providers: operator setting first, then unique primary declarer.
        const QString preferred = m_preferredRoutes.value(service);
        if (!preferred.isEmpty()) {
            for (const qsizetype idx : indices) {
                if (m_extensions.at(idx).id == preferred)
                    return routeToSpecificExtension(preferred, service, key);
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
            return routeToSpecificExtension(primaryExt, service, key);

        return {ServiceRouteResult::Status::Ambiguous, {}, service, {}, candidates,
                QStringLiteral("Multiple extensions provide %1. Choose a provider in Extensions settings.").arg(service)};
    }

    const auto disabledIt = m_disabledByService.constFind(service);
    if (disabledIt != m_disabledByService.cend() && !disabledIt.value().isEmpty()) {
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
        return {ServiceRouteResult::Status::ExtensionDisabled, first.id, service, {}, disabledIds, msg};
    }

    return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {},
            QStringLiteral("No installed extension provides playback for %1.").arg(service)};
}

ServiceRouteResult ServiceRoutingTable::routeAccountListing(
    const QString &service, const QString &key, const QString &owningExtensionId, const QString &instance) const
{
    if (key.isEmpty()) {
        return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {},
                QStringLiteral("Listing is missing an item key.")};
    }
    if (!owningExtensionId.isEmpty())
        return routeToSpecificExtension(owningExtensionId, service, key);

    if (!instance.isEmpty()) {
        const qsizetype slash = instance.indexOf(QLatin1Char('/'));
        if (slash > 0) {
            const QString prefixExt = instance.left(slash);
            if (m_extensionIndex.contains(prefixExt))
                return routeToSpecificExtension(prefixExt, service, key);
        }
    }

    // Pre-conversion fallback for account listings whose service equals an installed extension ID.
    if (!service.isEmpty() && m_extensionIndex.contains(service)
        && (instance.isEmpty() || instance.startsWith(service + QLatin1Char('/')))) {
        return routeToSpecificExtension(service, service, key);
    }

    const QString msg = service.isEmpty()
        ? QStringLiteral("Owning extension is not installed.")
        : QStringLiteral("No owning extension is installed for %1.").arg(service);
    return {ServiceRouteResult::Status::NoProvider, {}, service, {}, {}, msg};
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
    return m_extensions == other.m_extensions && m_preferredRoutes == other.m_preferredRoutes;
}
