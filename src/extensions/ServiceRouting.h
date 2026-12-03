#pragma once

#include "core/MediaRef.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionTypes.h"

#include <QHash>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVector>
#include <memory>
#include <optional>
#include <string>

struct Track;
namespace muzaiten::domain { class CoreStore; }

struct ExtensionRouteEntry {
    QString id;
    QString name;
    bool valid = false;
    bool enabled = false;
    bool declaresMediaResolve = false;
    bool grantedMediaResolve = false;
    bool usesConnections = false;
    bool reportsPlayback = false;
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
        return usesConnections || !activeConnectionId.isEmpty() || !eligibleAccounts().isEmpty();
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

    bool found() const { return !recordingId.empty(); }
};

// Immutable snapshot of manifest-declared service routing built by ExtensionHost.
class ServiceRoutingTable final {
public:
    static inline const QString settingPrefix = QStringLiteral("extensions.serviceRoute.");

    enum class ConnectionStorage { Loading, Loaded, Unavailable };

    static std::shared_ptr<const ServiceRoutingTable> empty();
    static std::shared_ptr<const ServiceRoutingTable> build(
        QVector<ExtensionRouteEntry> extensions,
        QHash<QString, QString> preferredRoutes = {}, ConnectionStorage storage = ConnectionStorage::Loaded);

    ConnectionStorage connectionStorage() const { return m_connectionStorage; }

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

    ConnectionStorage m_connectionStorage = ConnectionStorage::Loaded;
    QVector<ExtensionRouteEntry> m_extensions;
    QHash<QString, qsizetype> m_extensionIndex;
    QHash<QString, QVector<qsizetype>> m_eligibleByService;
    QHash<QString, QVector<qsizetype>> m_disabledByService;
    QHash<QString, QVector<qsizetype>> m_actionEligibleByService;
    QHash<QString, QVector<qsizetype>> m_actionDisabledByService;
    QHash<QString, QString> m_preferredRoutes;
};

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

Q_DECLARE_METATYPE(std::shared_ptr<const ServiceRoutingTable>)
