#pragma once

#include "core/Track.h"

#include <optional>
#include <string>
#include <string_view>

struct ExtensionServiceItem {
    std::string subjectKind;
    std::string service;
    std::string item;
    std::optional<bool> playable = std::nullopt;
    bool operator==(const ExtensionServiceItem &) const = default;
};

namespace ExtensionCatalogue {

enum class ReportedScope { Unspecified, Account, Public };

enum class ObservationScope : int {
    Public = 0,
    Account = 1,
};

// Reserved account-lane owner token for extensions with no account connection.
inline constexpr std::string_view extensionOwnerAccountToken{"@extension"};
inline constexpr std::string_view extensionOwnerAccountTokenUtf8{"@extension"};

using Reference = EntityReference;

struct Source {
    Reference ref;
    ReportedScope reportedScope = ReportedScope::Unspecified;
    bool operator==(const Source &) const = default;
};

} // namespace ExtensionCatalogue
