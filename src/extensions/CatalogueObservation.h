#pragma once

#include "domain/DomainCommands.h"
#include "extensions/ExtensionCatalogue.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class ExtensionHost;

namespace ExtensionCatalogue {

struct ObservationSelection {
    std::string route;
    std::uint64_t serial;
    Async::RequestId request;
    std::optional<std::size_t> row; // Absent for a detail result.
    Detail expected;
};

struct AdmissionRequest {
    ObservationSelection selection;
    std::string id; // Reused for retries of the same explicit act.
};
using AdmissionResult = muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome>;
using AdmissionReply = std::function<void(AdmissionResult)>;

// Durable lookup coordinate within the host profile.
struct ObservationIdentity {
    ObservationScope scope = ObservationScope::Account;
    std::string extension, account;
    Reference ref;
    muzaiten::musicdata::RecordKind recordKind = muzaiten::musicdata::RecordKind::Recording;

    static ObservationIdentity publicCoordinate(const Reference &ref, muzaiten::musicdata::RecordKind recordKind)
    {
        return {ObservationScope::Public, {}, {}, ref, recordKind};
    }

    static ObservationIdentity accountCoordinate(const std::string &extension, const std::string &account,
                                                 const Reference &ref, muzaiten::musicdata::RecordKind recordKind)
    {
        return {ObservationScope::Account, extension, account, ref, recordKind};
    }

    [[nodiscard]] bool valid() const
    {
        if (ref.service.empty() || ref.item.empty() || ref.key.empty()) return false;
        if (scope == ObservationScope::Public) return extension.empty() && account.empty();
        return !extension.empty() && !account.empty();
    }

    bool operator==(const ObservationIdentity &) const = default;
    operator muzaiten::domain::ObservationIdentity() const
    {
        return muzaiten::domain::ObservationIdentity{
            static_cast<muzaiten::domain::ObservationScope>(scope),
            extension,
            account,
            ref.service,
            ref.item,
            ref.key,
            recordKind,
        };
    }
};

struct ObservationIdentityHash {
    std::size_t operator()(const ObservationIdentity &key) const noexcept
    {
        std::size_t h = std::hash<int>{}(static_cast<int>(key.scope));
        auto combine = [&](std::size_t v) {
            h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        combine(std::hash<std::string>{}(key.extension));
        combine(std::hash<std::string>{}(key.account));
        combine(std::hash<std::string>{}(key.ref.service));
        combine(std::hash<std::string>{}(key.ref.item));
        combine(std::hash<std::string>{}(key.ref.key));
        combine(std::hash<int>{}(static_cast<int>(key.recordKind)));
        return h;
    }
};

using ObservationAssignments = std::unordered_map<ObservationIdentity, std::string, ObservationIdentityHash>;

struct LocalCreditSlot {
    std::size_t slotIndex = 0;
    std::string name;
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
    std::unordered_map<std::size_t, std::string> localCreditArtists = {};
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
    [[nodiscard]] const std::vector<ObservationIdentity> &requiredIdentities() const { return required; }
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
    [[nodiscard]] const std::vector<LocalCreditSlot> &localCreditSlots() const { return localCredits; }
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
        std::vector<std::string> declaredServices = {};
        std::string extension;
        std::string account;
        Reference subjectRef;
        std::optional<Reference> listingRef = {};
        Item item;
        muzaiten::musicdata::RecordKind subjectRecordKind = muzaiten::musicdata::RecordKind::Recording;
        std::vector<std::string> listingIdentifiers = {};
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
    std::vector<std::string> declaredServices;
    std::string ownerExtension;
    std::string ownerAccount;
    Item item;
    std::optional<Reference> listingRef;
    std::vector<std::string> listingIdentifiers;
    std::vector<ObservationIdentity> required;
    std::optional<std::size_t> listingIdentityIndex;
    std::vector<LocalCreditSlot> localCredits;
};

[[nodiscard]] bool isPublicCatalogueSubject(const std::vector<std::string> &declaredServices, const Item &item);
[[nodiscard]] bool isPublicCatalogueListing(const std::vector<std::string> &declaredServices, const Item &item);
[[nodiscard]] bool isPublicCatalogueArtist(const std::vector<std::string> &declaredServices, const Source &artist);

using PrepareObservation = std::expected<PreparedObservation, ObservationError>;
} // namespace ExtensionCatalogue

template <>
struct std::hash<ExtensionCatalogue::ObservationIdentity> {
    std::size_t operator()(const ExtensionCatalogue::ObservationIdentity &key) const noexcept
    {
        return ExtensionCatalogue::ObservationIdentityHash{}(key);
    }
};

class ServiceRoutingTable;

std::optional<std::string> resolveCatalogueItemObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const ExtensionCatalogue::Session &session,
    const ExtensionCatalogue::Item &item,
    muzaiten::musicdata::RecordKind recordKind,
    bool *collisionRefused = nullptr);
