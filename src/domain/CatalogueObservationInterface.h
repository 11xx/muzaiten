#pragma once

#include "musicdata/Cbor.h"
#include "musicdata/RecordShape.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace muzaiten::domain {

struct AdmitCatalogue;

enum class ObservationScope : int {
    Public = 0,
    Account = 1,
};

// Reserved account-lane owner token for extensions with no account connection.
inline constexpr std::string_view extensionOwnerAccountTokenUtf8{"@extension"};

// Durable lookup coordinate within the host profile.
struct ObservationIdentity {
    ObservationScope scope = ObservationScope::Account;
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string key;
    musicdata::RecordKind recordKind = musicdata::RecordKind::Recording;

    static ObservationIdentity publicCoordinate(std::string service, std::string item, std::string key,
                                                musicdata::RecordKind recordKind)
    {
        return {ObservationScope::Public, {}, {}, std::move(service), std::move(item), std::move(key), recordKind};
    }

    static ObservationIdentity accountCoordinate(std::string extension, std::string account,
                                                 std::string service, std::string item, std::string key,
                                                 musicdata::RecordKind recordKind)
    {
        return {ObservationScope::Account, std::move(extension), std::move(account),
                std::move(service), std::move(item), std::move(key), recordKind};
    }

    [[nodiscard]] bool valid() const
    {
        if (service.empty() || item.empty() || key.empty()) return false;
        if (scope == ObservationScope::Public) return extension.empty() && account.empty();
        return !extension.empty() && !account.empty();
    }

    bool operator==(const ObservationIdentity &) const = default;
};

struct ObservationIdentityHash {
    std::size_t operator()(const ObservationIdentity &k) const noexcept
    {
        std::size_t h = std::hash<int>{}(static_cast<int>(k.scope));
        auto mix = [&h](std::size_t v) noexcept {
            h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        mix(std::hash<std::string>{}(k.extension));
        mix(std::hash<std::string>{}(k.account));
        mix(std::hash<std::string>{}(k.service));
        mix(std::hash<std::string>{}(k.item));
        mix(std::hash<std::string>{}(k.key));
        mix(std::hash<int>{}(static_cast<int>(k.recordKind)));
        return h;
    }
};

using ObservationAssignments = std::unordered_map<ObservationIdentity, std::string, ObservationIdentityHash>;

struct ObservationLocalCreditSlot {
    std::size_t slotIndex = 0;
    std::string name;
    bool operator==(const ObservationLocalCreditSlot &) const = default;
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
    std::string evidence;
    std::string origin;
    std::int64_t at = 0;
    std::unordered_map<std::size_t, std::string> localCreditArtists = {};
    std::optional<ObservationLinkAssignment> listingOfLink = {};
    std::vector<ObservationIdentifiedByAssignment> identifiedByLinks = {};
    bool reuseExistingListing = false;
    bool omitListing = false;
};

struct ObservationDesiredIdentifiedBy {
    ObservationIdentity from;
    std::string key;
};

// Pure-domain interface implemented by ExtensionCatalogue::PreparedObservation
// in muzaiten_runtime so muzaiten_domain stays free of extension/Qt types.
class PreparedCatalogueObservation {
public:
    virtual ~PreparedCatalogueObservation() = default;

    [[nodiscard]] virtual std::vector<ObservationIdentity> domainRequiredIdentities() const = 0;
    [[nodiscard]] virtual ObservationScope domainEffectiveScope() const = 0;
    [[nodiscard]] virtual std::optional<ObservationScope> domainListingScope() const = 0;
    [[nodiscard]] virtual ObservationIdentity domainSubjectIdentity() const = 0;
    [[nodiscard]] virtual bool domainHasListing() const = 0;
    [[nodiscard]] virtual std::optional<ObservationIdentity> domainListingIdentity() const = 0;
    [[nodiscard]] virtual bool domainEmitsListingOf() const = 0;
    [[nodiscard]] virtual bool domainAllowsLegacyMediaReuse() const = 0;
    [[nodiscard]] virtual std::vector<ObservationLocalCreditSlot> domainLocalCreditSlots() const = 0;
    [[nodiscard]] virtual std::vector<ObservationDesiredIdentifiedBy> domainDesiredIdentifiedBy() const = 0;
    [[nodiscard]] virtual musicdata::Bytes domainEncodeAct() const = 0;
    [[nodiscard]] virtual std::optional<AdmitCatalogue> domainMaterialize(
        const ObservationAssignments &assignments, const ObservationFact &fact) const = 0;
};

} // namespace muzaiten::domain
