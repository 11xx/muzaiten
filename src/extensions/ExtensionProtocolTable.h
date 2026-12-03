#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace muzaiten::extensions::protocol {

enum class Direction : std::uint8_t {
    HostToExtension,
    ExtensionToHost,
    Bidirectional,
};

enum class CapabilityStatus : std::uint8_t {
    Active,
    Reserved,
};

enum class ConnectionsRequirement : std::uint8_t {
    Never,
    Always,
    AccountCredentialDeclared,
};

enum class ScopePolicy : std::uint8_t {
    None,
    Required,
    WhenConnectionsGranted,
    ConditionalMenuOrCatalogue,
    PerCredentialDeclaration,
    AccountOnly,
};

enum class ReadinessPolicy : std::uint8_t {
    HelloOnly,
    ConnectionBound,
    CapabilityReady,
    PerCredentialScope,
    ConditionalPlacement,
};

enum class DeadlineModel : std::uint8_t {
    Fixed,
    SharedJob,
    ReverseCap,
    ReverseCapWithCoreRead,
    ReverseCapWithFlow,
};

enum class ReplyLineLimit : std::uint8_t {
    Default,
    Bulk,
};

enum class UnknownParamPolicy : std::uint8_t {
    Ignore,
    Reject,
};

enum class ErrorGroup : std::uint8_t {
    Common,
    Scoped,
    Service,
    Store,
    Domain,
};

enum class FrameWireType : std::uint8_t {
    Hello,
    Cancel,
    Notify,
    Event,
    Ack,
    Log,
};

struct ErrorMask {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;

    constexpr bool contains(std::uint8_t bitIndex) const noexcept
    {
        if (bitIndex < 64U) {
            return (lo & (std::uint64_t{1} << bitIndex)) != 0U;
        }
        if (bitIndex < 128U) {
            return (hi & (std::uint64_t{1} << (bitIndex - 64U))) != 0U;
        }
        return false;
    }

    constexpr ErrorMask operator|(ErrorMask other) const noexcept
    {
        return ErrorMask{lo | other.lo, hi | other.hi};
    }

    constexpr bool empty() const noexcept { return lo == 0U && hi == 0U; }
    constexpr bool operator==(const ErrorMask &) const noexcept = default;
};

struct TransportLimits {
    std::uint32_t protocolVersion;
    std::uint32_t manifestVersion;
    std::size_t defaultLineBytes;
    std::size_t bulkLineBytes;
    std::uint32_t maxInflightPerDirection;
    std::uint64_t maxSafeId;
    std::uint32_t helloDeadlineMs;
    std::uint32_t cancelReplyDeadlineMs;
    std::uint32_t reverseRpcMaxDeadlineMs;
    std::size_t cursorMaxBytes;
    std::uint32_t eofShutdownGraceMs;
    std::uint32_t maxJsonDepth;
    std::uint32_t tombstoneMaxEntries;
    std::uint32_t tombstoneTtlMs;
};

struct ManifestLimits {
    std::uint32_t manifestVersion;
    std::size_t maxFileBytes;
    std::uint32_t maxNameChars;
    std::uint32_t maxVersionChars;
    std::uint32_t maxPublisherChars;
    std::uint32_t maxArgs;
    std::uint32_t maxArgChars;
    std::uint32_t maxCapabilities;
    std::uint32_t maxServices;
    std::size_t maxServiceTokenBytes;
    std::size_t maxItemTokenBytes;
    std::uint32_t credentialsMinEntries;
    std::uint32_t credentialsMaxEntries;
    std::uint32_t credentialMaxLabelChars;
    std::uint32_t credentialMaxPurposeChars;
    std::size_t credentialMinBytes;
    std::size_t credentialMaxBytesCeiling;
    std::uint32_t appConfigMaxEntries;
    std::size_t appConfigMaxValueBytes;
    std::uint32_t destinationsMinEntries;
    std::uint32_t destinationsMaxEntries;
    std::uint32_t destinationMaxLabelChars;
    std::uint32_t actionsMaxEntries;
    std::uint32_t actionMaxLabelChars;
    std::uint32_t actionMaxFormFields;
    std::size_t actionMaxFormLabelBytes;
    std::size_t actionMaxFormValueBytes;
    std::uint32_t cataloguePageMaxItems;
    std::uint32_t catalogueSearchMaxItems;
    std::uint32_t catalogueDetailMaxItems;
    std::uint32_t catalogueDetailDefaultItems;
    std::uint32_t catalogueHydrateMaxRefs;
    std::size_t catalogueHydrateMaxRefsBytes;
    std::size_t itemUrlMaxBytes;
    std::uint32_t presentationFeatureVersion;
};

struct CapabilityEntry {
    std::string_view name;
    CapabilityStatus status;
    bool optionalOnly;
    ConnectionsRequirement requiresConnectionsWhen;
    std::uint32_t prereqMask;
    std::uint8_t bitIndex;
    std::uint8_t mandatoryMethodCount;
    std::uint8_t optionalMethodCount;
    bool requiresCredentialsManifest;
    bool requiresFeedbackValuesManifest;

    constexpr bool isActive() const noexcept { return status == CapabilityStatus::Active; }
    constexpr bool isReserved() const noexcept { return status == CapabilityStatus::Reserved; }
};

struct ErrorEntry {
    std::string_view code;
    ErrorGroup group;
    std::uint8_t bitIndex;
    bool hasDetailSchema;
    bool hasRetryAfterMs;
    bool hasCredentialRevisionDetail;
};

struct MethodEntry {
    std::string_view name;
    Direction direction;
    std::string_view capability;
    std::uint32_t extraCapabilityMask;
    bool optionalInCapability;
    ScopePolicy scopePolicy;
    ReadinessPolicy readinessPolicy;
    std::uint32_t deadlineMs;
    DeadlineModel deadlineModel;
    ReplyLineLimit replyLineLimit;
    UnknownParamPolicy unknownParamPolicy;
    ErrorMask allowedErrors;
    ErrorMask scopedExtraErrors;
    ErrorMask perRefErrors;
};

struct FrameEntry {
    std::string_view name;
    FrameWireType wireType;
    std::string_view wireName;
    Direction direction;
    std::string_view capability;
    ScopePolicy scopePolicy;
    std::uint32_t deadlineMs;
    ReplyLineLimit replyLineLimit;
};

#if __has_include("extensions/ExtensionProtocolTables.inc")
#include "extensions/ExtensionProtocolTables.inc"
#else
#include "ExtensionProtocolTables.inc"
#endif

constexpr std::span<const CapabilityEntry> capabilities() noexcept { return kCapabilities; }
constexpr std::span<const ErrorEntry> errors() noexcept { return kErrors; }
constexpr std::span<const MethodEntry> methods() noexcept { return kMethods; }
constexpr std::span<const FrameEntry> frames() noexcept { return kFrames; }

namespace detail {
template<typename Entry, auto KeyProj>
constexpr std::optional<Entry> binaryFind(std::span<const Entry> table, std::string_view key) noexcept
{
    std::size_t lo = 0;
    std::size_t hi = table.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2U;
        const std::string_view candidate = table[mid].*KeyProj;
        if (candidate == key) {
            return table[mid];
        }
        if (candidate < key) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return std::nullopt;
}
} // namespace detail

constexpr std::optional<CapabilityEntry> findCapability(std::string_view name) noexcept
{
    return detail::binaryFind<CapabilityEntry, &CapabilityEntry::name>(capabilities(), name);
}

constexpr std::optional<ErrorEntry> findError(std::string_view code) noexcept
{
    return detail::binaryFind<ErrorEntry, &ErrorEntry::code>(errors(), code);
}

constexpr std::optional<MethodEntry> findMethod(std::string_view name) noexcept
{
    return detail::binaryFind<MethodEntry, &MethodEntry::name>(methods(), name);
}

constexpr std::optional<FrameEntry> findFrame(std::string_view name) noexcept
{
    return detail::binaryFind<FrameEntry, &FrameEntry::name>(frames(), name);
}

constexpr std::optional<FrameEntry> findFrameByWire(FrameWireType wireType, std::string_view wireName = {}) noexcept
{
    for (const auto &entry : frames()) {
        if (entry.wireType == wireType && entry.wireName == wireName) {
            return entry;
        }
    }
    return std::nullopt;
}

constexpr bool methodAllowsError(const MethodEntry &method, const ErrorEntry &error, bool scoped = false) noexcept
{
    if (method.allowedErrors.contains(error.bitIndex)) {
        return true;
    }
    return scoped && method.scopedExtraErrors.contains(error.bitIndex);
}

constexpr bool methodAllowsError(std::string_view methodName, std::string_view errorCode, bool scoped = false) noexcept
{
    const auto method = findMethod(methodName);
    const auto error = findError(errorCode);
    return method && error && methodAllowsError(*method, *error, scoped);
}

constexpr bool methodAllowsPerRefError(const MethodEntry &method, const ErrorEntry &error) noexcept
{
    return method.perRefErrors.contains(error.bitIndex);
}

constexpr bool methodAllowsPerRefError(std::string_view methodName, std::string_view errorCode) noexcept
{
    const auto method = findMethod(methodName);
    const auto error = findError(errorCode);
    return method && error && methodAllowsPerRefError(*method, *error);
}

constexpr std::size_t replyLineBytesFor(const MethodEntry &method, bool succeeded) noexcept
{
    return (succeeded && method.replyLineLimit == ReplyLineLimit::Bulk)
        ? kTransport.bulkLineBytes
        : kTransport.defaultLineBytes;
}

constexpr bool isBulkMethod(std::string_view methodName) noexcept
{
    const auto method = findMethod(methodName);
    return method && method->replyLineLimit == ReplyLineLimit::Bulk;
}

constexpr bool rejectsUnknownParams(std::string_view methodName) noexcept
{
    const auto method = findMethod(methodName);
    return method && method->unknownParamPolicy == UnknownParamPolicy::Reject;
}

} // namespace muzaiten::extensions::protocol
