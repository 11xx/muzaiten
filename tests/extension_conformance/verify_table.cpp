#include "extensions/ExtensionProtocolTable.h"

#include <cstddef>
#include <string_view>

namespace p = muzaiten::extensions::protocol;

namespace {

template<typename Entry, auto KeyProj>
consteval bool isStrictlySorted(std::span<const Entry> table)
{
    for (std::size_t i = 1; i < table.size(); ++i) {
        if (!((table[i - 1].*KeyProj) < (table[i].*KeyProj))) {
            return false;
        }
    }
    return true;
}

consteval std::size_t countActiveCapabilities()
{
    std::size_t n = 0;
    for (const auto &c : p::capabilities()) {
        if (c.isActive()) {
            ++n;
        }
    }
    return n;
}

consteval std::size_t countReservedCapabilities()
{
    std::size_t n = 0;
    for (const auto &c : p::capabilities()) {
        if (c.isReserved()) {
            ++n;
        }
    }
    return n;
}

consteval std::size_t countMethodsInDirection(p::Direction dir)
{
    std::size_t n = 0;
    for (const auto &m : p::methods()) {
        if (m.direction == dir) {
            ++n;
        }
    }
    return n;
}

consteval std::size_t countBulkMethods()
{
    std::size_t n = 0;
    for (const auto &m : p::methods()) {
        if (m.replyLineLimit == p::ReplyLineLimit::Bulk) {
            ++n;
        }
    }
    return n;
}

consteval std::size_t countStrictUnknownParamMethods()
{
    std::size_t n = 0;
    for (const auto &m : p::methods()) {
        if (m.unknownParamPolicy == p::UnknownParamPolicy::Reject) {
            ++n;
        }
    }
    return n;
}

consteval std::size_t countOptionalMethods()
{
    std::size_t n = 0;
    for (const auto &m : p::methods()) {
        if (m.optionalInCapability) {
            ++n;
        }
    }
    return n;
}

consteval bool allBitIndicesMatchPosition()
{
    for (std::size_t i = 0; i < p::capabilities().size(); ++i) {
        if (p::capabilities()[i].bitIndex != i) {
            return false;
        }
    }
    for (std::size_t i = 0; i < p::errors().size(); ++i) {
        if (p::errors()[i].bitIndex != i) {
            return false;
        }
    }
    return true;
}

consteval bool everyMethodAllowsCommonErrors()
{
    constexpr std::string_view common[] = {
        "busy", "canceled", "capability_denied", "invalid_request", "timeout", "unsupported",
    };
    for (const auto &m : p::methods()) {
        for (const auto code : common) {
            const auto err = p::findError(code);
            if (!err || !p::methodAllowsError(m, *err, false)) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

// Table cardinalities and strict sortedness.
static_assert(p::capabilities().size() == 20U);
static_assert(countActiveCapabilities() == 18U);
static_assert(countReservedCapabilities() == 2U);
static_assert(p::errors().size() == 52U);
static_assert(p::methods().size() == 28U);
static_assert(countMethodsInDirection(p::Direction::HostToExtension) == 21U);
static_assert(countMethodsInDirection(p::Direction::ExtensionToHost) == 7U);
static_assert(p::frames().size() == 10U);
static_assert(isStrictlySorted<p::CapabilityEntry, &p::CapabilityEntry::name>(p::capabilities()));
static_assert(isStrictlySorted<p::ErrorEntry, &p::ErrorEntry::code>(p::errors()));
static_assert(isStrictlySorted<p::MethodEntry, &p::MethodEntry::name>(p::methods()));
static_assert(isStrictlySorted<p::FrameEntry, &p::FrameEntry::name>(p::frames()));
static_assert(allBitIndicesMatchPosition());

// Transport and manifest invariants.
static_assert(p::kTransport.protocolVersion == 2U);
static_assert(p::kTransport.manifestVersion == 1U);
static_assert(p::kTransport.defaultLineBytes == 1048576UZ);
static_assert(p::kTransport.bulkLineBytes == 16777216UZ);
static_assert(p::kTransport.maxInflightPerDirection == 16U);
static_assert(p::kTransport.maxSafeId == 9007199254740991ULL);
static_assert(p::kTransport.helloDeadlineMs == 5000U);
static_assert(p::kTransport.cancelReplyDeadlineMs == 2000U);
static_assert(p::kTransport.reverseRpcMaxDeadlineMs == 8000U);
static_assert(p::kTransport.cursorMaxBytes == 512UZ);
static_assert(p::kTransport.eofShutdownGraceMs == 500U);
static_assert(p::kTransport.maxJsonDepth == 16U);
static_assert(p::kManifestLimits.credentialsMinEntries == 1U);
static_assert(p::kManifestLimits.credentialsMaxEntries == 16U);
static_assert(p::kManifestLimits.credentialMaxLabelChars == 80U);
static_assert(p::kManifestLimits.credentialMaxPurposeChars == 256U);
static_assert(p::kManifestLimits.credentialMaxBytesCeiling == 16384UZ);
static_assert(p::kManifestLimits.appConfigMaxEntries == 16U);
static_assert(p::kManifestLimits.appConfigMaxValueBytes == 256UZ);
static_assert(p::kManifestLimits.presentationFeatureVersion == 1U);

// Bulk reply, strict unknown-param, optional method, and capability grants.
static_assert(countBulkMethods() == 2U);
static_assert(p::isBulkMethod("actions.invoke"));
static_assert(p::isBulkMethod("playlists.read"));
static_assert(!p::isBulkMethod("catalogue.page"));
static_assert(p::replyLineBytesFor(*p::findMethod("actions.invoke"), true) == 16777216UZ);
static_assert(p::replyLineBytesFor(*p::findMethod("actions.invoke"), false) == 1048576UZ);
static_assert(p::replyLineBytesFor(*p::findMethod("catalogue.page"), true) == 1048576UZ);

static_assert(countStrictUnknownParamMethods() == 3U);
static_assert(p::rejectsUnknownParams("secrets.get"));
static_assert(p::rejectsUnknownParams("secrets.put"));
static_assert(p::rejectsUnknownParams("secrets.delete"));
static_assert(!p::rejectsUnknownParams("catalogue.page"));

static_assert(countOptionalMethods() == 1U);
static_assert(p::findMethod("radio.tune")->optionalInCapability);
static_assert(!p::findMethod("catalogue.hydrate")->optionalInCapability);

static_assert(p::findCapability("secrets")->optionalOnly);
static_assert(p::findCapability("secrets")->requiresConnectionsWhen == p::ConnectionsRequirement::AccountCredentialDeclared);
static_assert(p::findCapability("secrets")->requiresCredentialsManifest);
static_assert(p::findCapability("library.files")->optionalOnly);
static_assert(!p::findCapability("catalogue.hydrate")->optionalOnly);
static_assert(p::findCapability("feedback")->requiresFeedbackValuesManifest);
static_assert(p::findCapability("operations")->isReserved());
static_assert(p::findCapability("ui.surface")->isReserved());

// Deadlines across H->E and E->H methods.
static_assert(p::findMethod("actions.invoke")->deadlineMs == 30000U);
static_assert(p::findMethod("playlists.read")->deadlineMs == 30000U);
static_assert(p::findMethod("playlists.apply_diff")->deadlineMs == 30000U);
static_assert(p::findMethod("accounts.list")->deadlineMs == 15000U);
static_assert(p::findMethod("accounts.switch")->deadlineMs == 15000U);
static_assert(p::findMethod("lease.check")->deadlineMs == 4000U);
static_assert(p::findMethod("lease.release")->deadlineMs == 2000U);
static_assert(p::findMethod("media.resolve")->deadlineMs == 8000U);
static_assert(p::findMethod("secrets.get")->deadlineMs == 8000U);
static_assert(p::findMethod("library.read")->deadlineMs == 8000U);

// Error bitmask semantics and absence of retired v1 codes.
static_assert(everyMethodAllowsCommonErrors());
static_assert(p::methodAllowsError("catalogue.page", "stale_connection", false));
static_assert(!p::methodAllowsError("media.resolve", "stale_connection", false));
static_assert(p::methodAllowsError("media.resolve", "stale_connection", true));
static_assert(!p::methodAllowsError("secrets.get", "stale_connection", false));
static_assert(p::methodAllowsError("secrets.get", "stale_connection", true));
static_assert(p::methodAllowsError("secrets.get", "credential_expired", false));
static_assert(!p::methodAllowsError("secrets.get", "credential_invalid", false));
static_assert(p::methodAllowsError("catalogue.page", "credential_invalid", true));
static_assert(p::methodAllowsError("catalogue.page", "credential_expired", true));
static_assert(p::methodAllowsError("playlists.apply_diff", "playlist_occurrence_unavailable", true));
static_assert(!p::methodAllowsError("lease.release", "offline", true));

static_assert(p::methodAllowsPerRefError("catalogue.hydrate", "removed"));
static_assert(p::methodAllowsPerRefError("catalogue.hydrate", "unsupported"));
static_assert(p::methodAllowsPerRefError("catalogue.hydrate", "rate_limited"));
static_assert(p::methodAllowsPerRefError("catalogue.hydrate", "credential_expired"));
static_assert(!p::methodAllowsPerRefError("catalogue.hydrate", "stale_cursor"));

static_assert(p::findError("rate_limited")->hasRetryAfterMs);
static_assert(p::findError("credential_invalid")->hasCredentialRevisionDetail);
static_assert(p::findError("credential_expired")->hasCredentialRevisionDetail);

// Retired v1 error codes must not exist in kErrors.
static_assert(!p::findError("unknown_method").has_value());
static_assert(!p::findError("unsupported_feedback").has_value());
static_assert(!p::findError("not_supported").has_value());
static_assert(!p::findError("invalid_feedback").has_value());
static_assert(!p::findError("unknown_item").has_value());
static_assert(!p::findError("playlist_not_found").has_value());
static_assert(!p::findError("needs_sign_in").has_value());
static_assert(!p::findError("upstream_unavailable").has_value());
static_assert(!p::findError("unavailable").has_value());
static_assert(!p::findError("extension_busy").has_value());
static_assert(!p::methodAllowsError("catalogue.detail", "unknown_item", true));
static_assert(!p::methodAllowsError("playlists.read", "playlist_not_found", true));

// Non-RPC frame lookups.
static_assert(p::findFrame("hello").has_value());
static_assert(p::findFrame("hello")->deadlineMs == 5000U);
static_assert(p::findFrame("cancel")->deadlineMs == 2000U);
static_assert(p::findFrameByWire(p::FrameWireType::Notify, "credential.changed").has_value());
static_assert(p::findFrameByWire(p::FrameWireType::Event, "playback.session").has_value());
static_assert(p::findFrameByWire(p::FrameWireType::Ack)->direction == p::Direction::ExtensionToHost);
