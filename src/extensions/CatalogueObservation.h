#pragma once

#include "domain/DomainCommands.h"
#include "extensions/ExtensionCatalogue.h"

#include <QHash>
#include <expected>

class ExtensionHost;

namespace ExtensionCatalogue {

struct ObservationSelection {
    QString route;
    quint64 serial;
    Async::RequestId request;
    std::optional<qsizetype> row; // Absent for a detail result.
    Detail expected;
};

struct AdmissionRequest {
    ObservationSelection selection;
    QString id; // Reused for retries of the same explicit act.
};
using AdmissionResult = muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome>;
using AdmissionReply = std::function<void(AdmissionResult)>;

// Durable lookup coordinate within the host profile.
struct ObservationIdentity {
    ObservationScope scope = ObservationScope::Account;
    QString extension, account;
    Reference ref;
    muzaiten::musicdata::RecordKind recordKind = muzaiten::musicdata::RecordKind::Recording;

    static ObservationIdentity publicCoordinate(const Reference &ref, muzaiten::musicdata::RecordKind recordKind)
    {
        return {ObservationScope::Public, {}, {}, ref, recordKind};
    }

    static ObservationIdentity accountCoordinate(const QString &extension, const QString &account,
                                                 const Reference &ref, muzaiten::musicdata::RecordKind recordKind)
    {
        return {ObservationScope::Account, extension, account, ref, recordKind};
    }

    [[nodiscard]] bool valid() const
    {
        if (ref.service.empty() || ref.item.empty() || ref.key.empty()) return false;
        if (scope == ObservationScope::Public) return extension.isEmpty() && account.isEmpty();
        return !extension.isEmpty() && !account.isEmpty();
    }

    bool operator==(const ObservationIdentity &) const = default;
    operator muzaiten::domain::ObservationIdentity() const
    {
        return muzaiten::domain::ObservationIdentity{
            static_cast<muzaiten::domain::ObservationScope>(scope),
            extension.toStdString(),
            account.toStdString(),
            ref.service,
            ref.item,
            ref.key,
            recordKind,
        };
    }
    friend size_t qHash(const ObservationIdentity &key, size_t seed = 0) noexcept
    {
        return qHashMulti(seed, static_cast<int>(key.scope), key.extension, key.account,
                          QByteArrayView(key.ref.service.data(), static_cast<qsizetype>(key.ref.service.size())),
                          QByteArrayView(key.ref.item.data(), static_cast<qsizetype>(key.ref.item.size())),
                          QByteArrayView(key.ref.key.data(), static_cast<qsizetype>(key.ref.key.size())),
                          static_cast<int>(key.recordKind));
    }
};

using ObservationAssignments = QHash<ObservationIdentity, std::string>;

struct LocalCreditSlot {
    qsizetype slotIndex = 0;
    QString name;
    bool operator==(const LocalCreditSlot &) const = default;
};

struct ObservationLinkAssignment {
    std::string id;
    std::vector<std::string> supersedes = {};
};

struct ObservationIdentifiedByAssignment {
    std::string from;
    std::string key;
    std::string linkId;
};

struct ObservationFact {
    std::string evidence, origin;
    std::int64_t at; // Unix milliseconds of the observation.
    QHash<qsizetype, std::string> localCreditArtists = {};
    std::optional<ObservationLinkAssignment> listingOfLink = {};
    std::vector<ObservationIdentifiedByAssignment> identifiedByLinks = {};
    bool reuseExistingListing = false;
    bool omitListing = false;
};

struct ObservationError {
    enum Code {
        StaleSelection, SubjectMismatch, BrowseOnly, MissingTrackOwnership,
        MissingAssignment, InvalidAssignment, ConflictingAssignment, InvalidFact, InvalidRecord, RecordTooLarge
    };
    Code code;
    std::optional<ObservationIdentity> identity = {};
};

class PreparedObservation final : public muzaiten::domain::PreparedCatalogueObservation {
public:
    struct DesiredIdentifiedBy {
        ObservationIdentity from;
        std::string key;
    };

    [[nodiscard]] const Item &checkedItem() const { return item; }
    [[nodiscard]] const QList<ObservationIdentity> &requiredIdentities() const { return required; }
    [[nodiscard]] ObservationScope effectiveScope() const { return scope; }
    [[nodiscard]] std::optional<ObservationScope> listingScope() const { return listingEffectiveScope; }
    [[nodiscard]] const ObservationIdentity &subjectIdentity() const { return required.front(); }
    [[nodiscard]] bool hasListing() const { return listingIdentityIndex.has_value(); }
    [[nodiscard]] std::optional<ObservationIdentity> listingIdentity() const
    {
        return listingIdentityIndex ? std::optional<ObservationIdentity>(required[*listingIdentityIndex]) : std::nullopt;
    }
    [[nodiscard]] bool emitsListingOf() const { return emitListingOf && listingIdentityIndex.has_value(); }
    [[nodiscard]] bool allowsLegacyMediaReuse() const { return legacyMediaReuse; }
    [[nodiscard]] const QVector<LocalCreditSlot> &localCreditSlots() const { return localCredits; }
    [[nodiscard]] std::vector<DesiredIdentifiedBy> desiredIdentifiedBy() const;

    // Encodes the durable act before the writer allocates IDs or timestamps it.
    [[nodiscard]] muzaiten::musicdata::Bytes encodeAct() const;

    // The host authorizes admission at the write handoff.
    [[nodiscard]] std::expected<muzaiten::domain::AdmitCatalogue, ObservationError>
    materialize(const ObservationAssignments &assignments, const ObservationFact &fact) const;

    // muzaiten::domain::PreparedCatalogueObservation interface
    [[nodiscard]] std::vector<muzaiten::domain::ObservationIdentity> domainRequiredIdentities() const override;
    [[nodiscard]] muzaiten::domain::ObservationScope domainEffectiveScope() const override;
    [[nodiscard]] std::optional<muzaiten::domain::ObservationScope> domainListingScope() const override;
    [[nodiscard]] muzaiten::domain::ObservationIdentity domainSubjectIdentity() const override;
    [[nodiscard]] bool domainHasListing() const override;
    [[nodiscard]] std::optional<muzaiten::domain::ObservationIdentity> domainListingIdentity() const override;
    [[nodiscard]] bool domainEmitsListingOf() const override;
    [[nodiscard]] bool domainAllowsLegacyMediaReuse() const override;
    [[nodiscard]] std::vector<muzaiten::domain::ObservationLocalCreditSlot> domainLocalCreditSlots() const override;
    [[nodiscard]] std::vector<muzaiten::domain::ObservationDesiredIdentifiedBy> domainDesiredIdentifiedBy() const override;
    [[nodiscard]] muzaiten::musicdata::Bytes domainEncodeAct() const override;
    [[nodiscard]] std::optional<muzaiten::domain::AdmitCatalogue> domainMaterialize(
        const muzaiten::domain::ObservationAssignments &assignments,
        const muzaiten::domain::ObservationFact &fact) const override;

private:
    friend class ::ExtensionHost;
    struct Spec {
        ObservationScope subjectScope = ObservationScope::Account;
        std::optional<ObservationScope> listingScope = {};
        QStringList declaredServices = {};
        QString extension;
        QString account;
        Reference subjectRef;
        std::optional<Reference> listingRef = {};
        Item item;
        muzaiten::musicdata::RecordKind subjectRecordKind = muzaiten::musicdata::RecordKind::Recording;
        QVector<QString> listingIdentifiers = {};
        bool emitListingOf = false;
        bool allowLegacyMediaReuse = false;
    };

    explicit PreparedObservation(Spec spec);
    std::optional<ObservationIdentity> artistIdentity(const Source &artist) const;
    void collectCreditAndContributorIdentities();

    ObservationScope scope = ObservationScope::Account;
    std::optional<ObservationScope> listingEffectiveScope;
    bool emitListingOf = false;
    bool legacyMediaReuse = false;
    QStringList declaredServices;
    QString ownerExtension;
    QString ownerAccount;
    Item item;
    std::optional<Reference> listingRef;
    QVector<QString> listingIdentifiers;
    QList<ObservationIdentity> required;
    std::optional<qsizetype> listingIdentityIndex;
    QVector<LocalCreditSlot> localCredits;
};

[[nodiscard]] bool isPublicCatalogueSubject(const QStringList &declaredServices, const Item &item);
[[nodiscard]] bool isPublicCatalogueListing(const QStringList &declaredServices, const Item &item);
[[nodiscard]] bool isPublicCatalogueArtist(const QStringList &declaredServices, const Source &artist);

using PrepareObservation = std::expected<PreparedObservation, ObservationError>;
}

class ServiceRoutingTable;

std::optional<std::string> resolveCatalogueItemObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const ExtensionCatalogue::Session &session,
    const ExtensionCatalogue::Item &item,
    muzaiten::musicdata::RecordKind recordKind,
    bool *collisionRefused = nullptr);
