#pragma once

#include "core/MediaRef.h"
#include "core/Track.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionTypes.h"

#include <QHash>
#include <QMetaType>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace muzaiten::domain {
class CoreStore;
struct CoreViewOptions;
}

struct ExtensionRouteEntry {
    QString id;
    QString name;
    bool valid = false;
    bool enabled = false;
    bool declaresMediaResolve = false;
    bool grantedMediaResolve = false;
    bool usesConnections = false;
    bool reportsPlayback = false;
    bool declaresConnections = false;
    bool accountAuthExpired = false;
    QStringList services;
    QVector<ExtensionServiceItem> serviceItems;
    QString activeConnectionId;
    QString activeAccountId;
    QStringList activeAccountConnectionIds;
    QStringList connectedAccountIds;
    QHash<QString, QString> accountPinsByConnection;

    bool isEligibleForPlayback() const { return valid && enabled && grantedMediaResolve; }
    bool isDisabledPlaybackProvider() const { return valid && declaresMediaResolve && !isEligibleForPlayback(); }
    QString primaryService() const { return services.isEmpty() ? QString{} : services.first(); }
    QStringList eligibleAccounts() const;
    bool hasAccountConnections() const
    {
        return declaresConnections || usesConnections || !activeConnectionId.isEmpty() || !eligibleAccounts().isEmpty();
    }
    std::optional<ExtensionServiceItem> serviceItemFor(QStringView subjectKind) const;
    std::optional<ExtensionServiceItem> playableServiceItem() const;
    bool operator==(const ExtensionRouteEntry &) const = default;
};

struct ServiceRouteResult {
    enum class Status { Routed, Ambiguous, ExtensionDisabled, ConnectionsLoading, AccountNotSignedIn, ChooseAccount, NoProvider };
    Status status = Status::NoProvider;
    QString extensionId;
    QString connectionId;
    QString service;
    QString uri;
    QStringList candidates;
    QString message;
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
    QString account;
    bool collisionRefused = false;
    bool fromHeldListing = false;
    bool pairConflict = false;

    bool found() const { return !recordingId.empty(); }
};

// Canonical owner coordinate for extension-backed tracks, caches, patches, and edits.
// Public coordinates carry an empty account and never match account-scoped coordinates.
struct ExtensionTrackOwnerKey {
    QString uri;
    ExtensionCatalogue::ObservationScope scope = ExtensionCatalogue::ObservationScope::Account;
    QString extension;
    QString account;

    bool valid() const
    {
        if (uri.isEmpty() || extension.isEmpty()) return false;
        if (scope == ExtensionCatalogue::ObservationScope::Public)
            return account.isEmpty();
        return !account.isEmpty();
    }
    bool isPublic() const { return scope == ExtensionCatalogue::ObservationScope::Public; }
    bool operator==(const ExtensionTrackOwnerKey &) const = default;
    QString cacheKey() const
    {
        const QString scopeTag = scope == ExtensionCatalogue::ObservationScope::Public
            ? QStringLiteral("0")
            : QStringLiteral("1");
        return QStringLiteral("ext-owner|") + scopeTag + QLatin1Char('|') + extension
            + QLatin1Char('|') + (scope == ExtensionCatalogue::ObservationScope::Public ? QString{} : account)
            + QLatin1Char('|') + uri;
    }
};

inline size_t qHash(const ExtensionTrackOwnerKey &key, size_t seed = 0) noexcept
{
    return qHashMulti(seed, key.uri, static_cast<int>(key.scope), key.extension, key.account);
}

// Immutable snapshot of manifest-declared service routing built by ExtensionHost.
class ServiceRoutingTable final {
public:
    static inline const QString settingPrefix = QStringLiteral("extensions.serviceRoute.");

    enum class ConnectionStorage { Loading, Loaded, Unavailable };

    static std::shared_ptr<const ServiceRoutingTable> empty();
    static std::shared_ptr<const ServiceRoutingTable> build(
        QVector<ExtensionRouteEntry> extensions,
        QHash<QString, QString> preferredRoutes = {}, ConnectionStorage storage = ConnectionStorage::Loaded,
        bool checkingFingerprints = false);

    bool checkingFingerprints() const { return m_checkingFingerprints; }
    bool observationOwnersReady() const { return !m_checkingFingerprints && m_connectionStorage == ConnectionStorage::Loaded; }
    ConnectionStorage connectionStorage() const { return m_connectionStorage; }
    bool isEmpty() const { return m_extensions.isEmpty(); }
    const QHash<QString, QString> &preferredRoutes() const { return m_preferredRoutes; }

    ServiceRouteResult routePublicListing(const QString &service, const QString &key) const;
    ServiceRouteResult routeAccountListing(const QString &service, const QString &key,
                                           const QString &owningExtensionId = {},
                                           const QString &owningAccountId = {},
                                           const QString &instance = {},
                                           const QString &savedAccountPin = {}) const;
    enum class TrackUse { Playback, ExtensionAction };
    ServiceRouteResult routeTrack(const Track &track, TrackUse use = TrackUse::Playback) const;
    QString playbackWaitReason(const Track &track, const ServiceRouteResult &route) const;
    QString artworkConnection(const ServiceRouteResult &route) const;
    DerivedPlaybackRefs derivePlaybackRefs(const QString &extensionId, const QString &itemKey) const;

    // An empty pin permits the ordinary route. A nonempty pin must belong to the active account.
    std::optional<QString> connectionForAccountPin(const QString &extensionId, const QString &pin) const;
    std::optional<ExtensionRouteEntry> extension(const QString &extensionId) const;
    QString primaryService(const QString &extensionId) const;
    QStringList declaredServices(const QString &extensionId) const;
    std::optional<ExtensionServiceItem> serviceItem(const QString &extensionId, QStringView subjectKind) const;
    std::optional<ExtensionServiceItem> playableServiceItem(const QString &extensionId) const;
    QVector<ExtensionRouteEntry> eligibleProviders(const QString &service) const;
    QString preferredExtension(const QString &service) const;

    bool operator==(const ServiceRoutingTable &other) const;

private:
    ServiceRouteResult routeToSpecificExtension(const QString &extensionId, const QString &service,
                                                const QString &key, const QString &connectionId = {},
                                                bool requirePlayback = true) const;
    ServiceRouteResult routePublicListingImpl(const QString &service, const QString &key,
                                              bool requirePlayback) const;
    ServiceRouteResult routeAccountListingImpl(const QString &service, const QString &key,
                                               const QString &owningExtensionId,
                                               const QString &owningAccountId,
                                               const QString &instance,
                                               bool requirePlayback,
                                               const QString &savedAccountPin = {}) const;

    bool m_checkingFingerprints = false;
    ConnectionStorage m_connectionStorage = ConnectionStorage::Loaded;
    QVector<ExtensionRouteEntry> m_extensions;
    QHash<QString, qsizetype> m_extensionIndex;
    QHash<QString, QVector<qsizetype>> m_eligibleByService;
    QHash<QString, QVector<qsizetype>> m_disabledByService;
    QHash<QString, QVector<qsizetype>> m_actionEligibleByService;
    QHash<QString, QVector<qsizetype>> m_actionDisabledByService;
    QHash<QString, QString> m_preferredRoutes;
};

// Single authoritative effective-scope decision for an extension coordinate claim.
// A coordinate is Public only when claimed Public, its service (and optional listing
// service) is declared on the extension, and its (service, item, key) passes registry
// validation. Every path (projection, provenance, admission, lookup) shares this rule.
ExtensionCatalogue::ObservationScope effectiveExtensionScope(
    const ServiceRoutingTable &routing,
    const QString &extensionId,
    ExtensionCatalogue::ReportedScope reportedScope,
    const ExtensionCatalogue::Reference &subjectRef,
    const QString &listingService = {});

bool isEffectivePublicCatalogueSource(
    const ServiceRoutingTable &routing,
    const QString &extensionId,
    const ExtensionCatalogue::Source &source,
    const QString &listingService = {});

// Applies the single effective-scope rule to a Track projected from a catalogue Item.
void applyEffectiveCatalogueScope(
    Track &track,
    const ServiceRoutingTable *routing,
    const QString &extensionId,
    const QString &sessionConnectionId,
    const ExtensionCatalogue::Source &source,
    bool playable = true);

// Applies the single effective-scope rule to a Track projected from an action items entry.
void applyEffectiveActionItemScope(
    Track &track,
    const ServiceRoutingTable *routing,
    const QString &extensionId,
    const QString &sessionConnectionId,
    const QString &wireScope,
    const QString &wireService,
    const QString &itemKey,
    const QString &itemListingId = {});

// Single authoritative effective-owner function shared by admission, lookup, projections,
// caches, rating updates, and the player. When `routing` is null (e.g., unit-test mock
// MediaResolver), `fallbackActiveConnection` supplies the active connection if any;
// `@extension` applies only when the extension has no account connection.
std::optional<ExtensionTrackOwnerKey> extensionTrackOwnerKey(
    const Track &track,
    const ServiceRoutingTable *routing = nullptr,
    const ServiceRouteResult *resolvedRoute = nullptr,
    const QString *fallbackActiveConnection = nullptr);

QString trackFlagCacheKey(const Track &track, const ServiceRoutingTable *routing = nullptr);
QString extensionAlbumCacheKey(const ExtensionTrackOwnerKey &owner, const QString &albumKey);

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
    const QString &connectionPin = {});

std::optional<std::string> resolveCatalogueItemObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const ExtensionCatalogue::Session &session,
    const ExtensionCatalogue::Item &item,
    muzaiten::musicdata::RecordKind recordKind,
    bool *collisionRefused = nullptr);

struct PublicExtensionMetadata {
    QString title;
    qint64 durationMs = 0;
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
    const QString &extensionId,
    const QString &connectionId,
    const QSet<QString> &allowedConnections,
    const muzaiten::domain::CoreStore *core,
    const ServiceRoutingTable *routing,
    const PublicMetadataCacheLookup &publicCacheLookup = {},
    const muzaiten::domain::CoreViewOptions *viewOptions = nullptr);

Q_DECLARE_METATYPE(std::shared_ptr<const ServiceRoutingTable>)
