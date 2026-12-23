#pragma once

#include "native/Utf8.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten {

// Typed namespaced identity carrying the owning store_generation alongside its
// local identifier so cross-generation references can be fenced before dispatch.
template <typename Tag>
struct TypedId {
    std::string storeGeneration;
    std::string value;

    bool isEmpty() const { return value.empty(); }
    bool hasGeneration() const { return !storeGeneration.empty(); }
    bool isValid() const { return !storeGeneration.empty() && !value.empty(); }
    bool matchesGeneration(std::string_view expectedGeneration) const
    {
        return !expectedGeneration.empty() && storeGeneration == expectedGeneration;
    }

    bool operator==(const TypedId &) const = default;
};

struct OccurrenceIdTag {};
struct PlayInstanceIdTag {};
struct RecordingIdTag {};
struct CommandIdTag {};

using OccurrenceIdRef = TypedId<OccurrenceIdTag>;
using PlayInstanceIdRef = TypedId<PlayInstanceIdTag>;
using RecordingIdRef = TypedId<RecordingIdTag>;
using CommandIdRef = TypedId<CommandIdTag>;

using PlayInstanceId = std::string;

enum class PlayInstanceState {
    None,
    Pending,
    Audible,
    Paused,
    Ended,
    Refused,
};

struct TimebaseSnapshot {
    PlayInstanceId playInstanceId;
    std::string occurrenceId;
    PlayInstanceState state = PlayInstanceState::None;
    std::int64_t positionMs = 0;
    double rate = 0.0;
    std::int64_t monotonicAtMs = 0;

    bool operator==(const TimebaseSnapshot &) const = default;
};

enum class ClientAccessTier {
    Interactive,
    Semantic,
    Diagnostic,
    Admin,
    Administrative = Admin,
};
using AccessTier = ClientAccessTier;

inline std::string accessTierName(ClientAccessTier tier)
{
    switch (tier) {
    case ClientAccessTier::Interactive: return "interactive";
    case ClientAccessTier::Semantic: return "semantic";
    case ClientAccessTier::Diagnostic: return "diagnostic";
    case ClientAccessTier::Admin: return "administrative";
    }
    return "semantic";
}

inline std::optional<ClientAccessTier> parseAccessTier(std::string_view text)
{
    const std::string normalized = native::toLowerAscii(native::trim(text));
    if (normalized == "interactive") return ClientAccessTier::Interactive;
    if (normalized == "semantic") return ClientAccessTier::Semantic;
    if (normalized == "diagnostic") return ClientAccessTier::Diagnostic;
    if (normalized == "admin" || normalized == "administrative") {
        return ClientAccessTier::Administrative;
    }
    return std::nullopt;
}

struct RuntimePrompt {
    enum class Kind { DsdTakeover };
    enum class Action { Decline, Accept };

    std::uint64_t requestId = 0;
    Kind kind = Kind::DsdTakeover;
    std::string deviceLabel;
    std::int64_t issuedMonotonicMs = 0;
    std::int64_t deadlineMonotonicMs = 0;
    Action defaultAction = Action::Decline;
    std::vector<ClientAccessTier> allowedTiers{ClientAccessTier::Interactive};

    bool allowsTier(ClientAccessTier tier) const
    {
        return std::ranges::find(allowedTiers, tier) != allowedTiers.end();
    }
    bool operator==(const RuntimePrompt &) const = default;
};

enum class PromptReplyStatus {
    Accepted,
    AlreadyResolved,
    Unauthorized,
    Expired,
};

struct PromptReplyResult {
    PromptReplyStatus status = PromptReplyStatus::AlreadyResolved;
    std::string errorCode;
    std::string errorMessage;
    std::uint64_t requestId = 0;
};

} // namespace muzaiten
