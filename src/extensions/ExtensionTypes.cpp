#include "extensions/ExtensionTypes.h"
#include "native/Crypto.h"
#include "native/FileAccessLimit.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <utility>

namespace {
using muzaiten::native::Json;

bool isLowerHexOfLength(std::string_view s, std::size_t expectedLen) noexcept
{
    if (s.size() != expectedLen) return false;
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool hasControlChar(std::string_view text) noexcept
{
    std::size_t offset = 0;
    char32_t cp = 0;
    while (offset < text.size()) {
        offset += muzaiten::native::decodeUtf8(text, offset, cp);
        if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)) return true;
    }
    return false;
}
} // namespace

bool extensionPositiveInteger(const Json &value, std::int64_t &out)
{
    const auto parsed = muzaiten::native::getInt64(value);
    if (!parsed.has_value()) {
        out = -1;
        return false;
    }
    out = *parsed;
    return out > 0 && out <= extensionSafeInteger;
}
Json ExtensionConnectionRef::toJson() const
{
    return {{"connection", id}, {"generation", generation}};
}
std::string ExtensionArtworkDescriptor::sha256Hex() const
{
    return (sha256 && sha256->size() == 32) ? muzaiten::native::toHex(*sha256) : std::string{};
}
Json ExtensionArtworkDescriptor::toJson() const
{
    Json obj{{"ref", ref}};
    if (const std::string hex = sha256Hex(); !hex.empty()) obj["sha256"] = hex;
    if (width && *width > 0) obj["width"] = *width;
    if (height && *height > 0) obj["height"] = *height;
    if (provisional) obj["provisional"] = true;
    return obj;
}
std::optional<ExtensionArtworkDescriptor> ExtensionArtworkDescriptor::parse(const Json &value)
{
    if (!value.is_object()) return std::nullopt;
    const Json *refVal = muzaiten::native::findField(value, "ref");
    if (refVal == nullptr || !refVal->is_string()) return std::nullopt;
    const std::string &ref = refVal->get_ref<const std::string &>();
    if (ref.empty() || ref.size() > 512 || !muzaiten::native::isValidUtf8(ref)
        || ref.find('\0') != std::string::npos || ref.find("://") != std::string::npos
        || hasControlChar(ref)) {
        return std::nullopt;
    }
    ExtensionArtworkDescriptor out;
    out.ref = ref;
    if (const Json *shaVal = muzaiten::native::findField(value, "sha256");
        shaVal != nullptr && !shaVal->is_null()) {
        if (!shaVal->is_string()) return std::nullopt;
        const std::string &hex = shaVal->get_ref<const std::string &>();
        if (!isLowerHexOfLength(hex, 64)) return std::nullopt;
        out.sha256 = muzaiten::native::fromHex(hex);
    }
    const auto readDimension = [&](std::string_view key, std::optional<int> &target) -> bool {
        const Json *dimVal = muzaiten::native::findField(value, key);
        if (dimVal == nullptr || dimVal->is_null()) return true;
        if (!dimVal->is_number()) return false;
        const auto n = muzaiten::native::getInt64(*dimVal);
        if (!n.has_value() || *n <= 0 || *n > 32768) return false;
        target = static_cast<int>(*n);
        return true;
    };
    if (!readDimension("w", out.width)
        || !readDimension("h", out.height)
        || !readDimension("width", out.width)
        || !readDimension("height", out.height)) {
        return std::nullopt;
    }
    if (const Json *provVal = muzaiten::native::findField(value, "provisional");
        provVal != nullptr && !provVal->is_null()) {
        if (!provVal->is_boolean()) return std::nullopt;
        out.provisional = provVal->get<bool>();
    }
    return out;
}
std::optional<ExtensionConnectionRef> ExtensionConnectionRef::read(const Json &object)
{
    const std::string id = muzaiten::native::getString(object, "connection");
    std::int64_t generation = 0;
    if (id == "@extension" || !isLowerHexOfLength(id, 32)
        || !extensionPositiveInteger(muzaiten::native::getValue(object, "generation"), generation)) return {};
    return ExtensionConnectionRef{id, generation};
}
std::string extensionReadinessName(ExtensionReadiness::State state)
{
    using State = ExtensionReadiness::State;
    switch (state) {
    case State::Ready: return "ready";
    case State::NeedsSignIn: return "needs-sign-in";
    case State::Degraded: return "degraded";
    case State::Unavailable: return "unavailable";
    }
    std::unreachable();
}
std::optional<ExtensionReadiness::State> ExtensionReadiness::parseState(std::string_view name)
{
    using State = ExtensionReadiness::State;
    for (const auto state : {State::Ready, State::NeedsSignIn, State::Degraded, State::Unavailable})
        if (extensionReadinessName(state) == name) return state;
    return {};
}

std::string extensionStateName(ExtensionStatus::State state)
{
    switch (state) {
    case ExtensionStatus::State::Disabled: return "disabled";
    case ExtensionStatus::State::NeedsApproval: return "needs-approval";
    case ExtensionStatus::State::NeedsUpdate: return "needs-update";
    case ExtensionStatus::State::Stopped: return "stopped";
    case ExtensionStatus::State::Starting: return "starting";
    case ExtensionStatus::State::Ready: return "ready";
    case ExtensionStatus::State::NeedsSignIn: return "needs-sign-in";
    case ExtensionStatus::State::NeedsAttention: return "needs-attention";
    case ExtensionStatus::State::Crashed: return "crashed";
    case ExtensionStatus::State::Refused: return "refused";
    }
    return "refused";
}
bool extensionCanInvokeActions(ExtensionStatus::State state)
{
    switch (state) {
    case ExtensionStatus::State::Disabled:
    case ExtensionStatus::State::NeedsApproval:
    case ExtensionStatus::State::NeedsUpdate:
    case ExtensionStatus::State::Crashed:
    case ExtensionStatus::State::Refused:
        return false;
    case ExtensionStatus::State::Stopped:
    case ExtensionStatus::State::Starting:
    case ExtensionStatus::State::Ready:
    case ExtensionStatus::State::NeedsSignIn:
    case ExtensionStatus::State::NeedsAttention:
        return true;
    }
    return false;
}
std::optional<ExtensionServiceItem> ExtensionStatus::serviceItemFor(std::string_view subjectKind) const
{
    for (const auto &entry : serviceItems) {
        if (entry.subjectKind == subjectKind) return entry;
    }
    return std::nullopt;
}

std::optional<ExtensionServiceItem> ExtensionStatus::playableServiceItem() const
{
    const ExtensionServiceItem *soleCandidate = nullptr;
    int candidateCount = 0;
    for (const auto &entry : serviceItems) {
        if (entry.playable.value_or(false)) return entry;
        if ((entry.subjectKind == "recording" || entry.subjectKind == "track")
            && entry.playable != std::optional<bool>(false)) {
            soleCandidate = &entry;
            ++candidateCount;
        }
    }
    if (candidateCount == 1 && soleCandidate) return *soleCandidate;
    return std::nullopt;
}

Json ExtensionStreamingCapacity::toJson() const
{
    return {{"peak_live_leases", peakLiveLeases},
            {"concurrent_reads", concurrentReads},
            {"min_speculative_resolve_interval_ms", minSpeculativeResolveIntervalMs},
            {"max_prefetch_depth", maxPrefetchDepth},
            {"declared", declared}};
}

Json ExtensionStatus::compatibilityJson() const
{
    if (state != State::NeedsUpdate) return Json::object();
    return {{"reason", lastError},
            {"missing", muzaiten::native::toJsonStringArray(missingRequirements)}};
}

std::string ExtensionStatus::fileAccess() const
{
    return ownFilesOnly && muzaiten::native::FileAccessLimit::available() ? "own" : "all";
}

std::string ExtensionStatus::compatibilityMessage() const
{
    std::string joined;
    for (std::size_t i = 0; i < missingRequirements.size(); ++i) {
        if (i > 0) joined += ", ";
        joined += missingRequirements[i];
    }
    return "Needs an update (" + lastError + ", " + joined + ")";
}

Json extensionStatusJson(const ExtensionStatus &status)
{
    Json actions = Json::array();
    for (const auto &a : status.actions) {
        Json actionObj{
            {"id", a.id},
            {"label", a.label},
            {"placement", a.placement},
            {"input", a.input},
        };
        if (a.catalogue.has_value()) {
            Json fields = Json::array();
            for (const auto &field : a.catalogue->fields) {
                fields.push_back(Json{
                    {"id", field.id},
                    {"label", field.label},
                });
            }
            actionObj["catalogue"] = Json{
                {"outcome", a.catalogue->outcome},
                {"fields", std::move(fields)},
            };
        }
        actions.push_back(std::move(actionObj));
    }
    Json destinations = Json::array();
    for (const auto &d : status.destinations) {
        destinations.push_back(Json{{"id", d.id}, {"label", d.label}});
    }
    Json serviceItems = Json::object();
    for (const auto &entry : status.serviceItems) {
        Json itemObj{{"service", entry.service}, {"item", entry.item}};
        if (entry.playable.has_value()) itemObj["playable"] = *entry.playable;
        serviceItems[entry.subjectKind] = std::move(itemObj);
    }
    Json readiness = Json::array();
    Json connections = Json::array();
    for (const auto &value : status.readiness) {
        Json row = value.connection ? value.connection->toJson() : Json::object();
        row["capability"] = value.capability;
        row["state"] = extensionReadinessName(value.state);
        if (!value.reason.empty()) row["reason"] = value.reason;
        readiness.push_back(std::move(row));
    }
    for (const auto &value : status.connections) {
        Json row = value.ref.toJson();
        row["connected"] = value.connected;
        row["retired"] = value.retired;
        if (!value.accountLabel.empty()) row["account_label"] = value.accountLabel;
        if (!value.accountHandle.empty()) row["account_handle"] = value.accountHandle;
        if (value.accountAvatar) row["account_avatar"] = value.accountAvatar->toJson();
        row["work"] = Json{
            {"active", value.work.active},
            {"pending", value.work.pending ? Json(*value.work.pending) : Json(nullptr)},
            {"unknown", value.work.unknown ? Json(*value.work.unknown) : Json(nullptr)},
            {"next_wake_ms", value.work.nextWakeMs ? Json(value.work.nextWakeMs) : Json(nullptr)},
        };
        connections.push_back(std::move(row));
    }
    const bool hasCatalogue = std::ranges::find(status.granted, std::string("catalogue")) != status.granted.end();
    Json out{
        {"source", status.releaseSource},
        {"trust", status.releaseTrust},
        {"publisher_fingerprint", status.publisherFingerprint},
        {"remote_version", status.remoteVersion},
        {"release_hold", status.releaseHold},
        {"auto_update", status.autoUpdate},
        {"auto_update_eligible", status.autoUpdateEligible},
        {"auto_update_reason", status.autoUpdateReason},
        {"failed_version", status.failedVersion},
        {"rollback_reason", status.rollbackReason},
        {"id", status.id},
        {"name", status.name},
        {"recommendation_label", status.recommendationLabel},
        {"version", status.version},
        {"publisher", status.publisher},
        {"executable", status.executable},
        {"file_access", status.fileAccess()},
        {"capabilities", muzaiten::native::toJsonStringArray(status.capabilities)},
        {"optional_capabilities", muzaiten::native::toJsonStringArray(status.optionalCapabilities)},
        {"available_optional", muzaiten::native::toJsonStringArray(status.availableOptional)},
        {"granted", muzaiten::native::toJsonStringArray(status.granted)},
        {"services", muzaiten::native::toJsonStringArray(status.services)},
        {"service_items", std::move(serviceItems)},
        {"streaming_capacity", status.streamingCapacity.toJson()},
        {"sign_in_available", status.signInAvailable},
        {"credential_cleanup_error", status.cleanupError},
        {"credential_cleanup_pending", static_cast<std::int64_t>(status.cleanupPending)},
        {"credential_cleanup_unindexed", static_cast<std::int64_t>(status.cleanupUnindexed)},
        {"capabilities_changed", status.capabilitiesChanged ? Json(*status.capabilitiesChanged) : Json(nullptr)},
        {"update_available", status.updateAvailable},
        {"approved_version", status.approvedVersion},
        {"has_migratable_session", status.hasMigratableSession},
        {"account_label", status.accountLabel},
        {"account_handle", status.accountHandle},
        {"readiness", std::move(readiness)},
        {"connections", std::move(connections)},
        {"compatibility", status.compatibilityJson()},
        {"enabled", extensionCanInvokeActions(status.state)},
        {"can_invoke_actions", extensionCanInvokeActions(status.state)},
        {"has_catalogue", hasCatalogue},
        {"state", extensionStateName(status.state)},
        {"message", status.message},
        {"actions", std::move(actions)},
        {"destinations", std::move(destinations)},
        {"outbox_backlog", status.outboxBacklog},
        {"oldest_unacked_ms", status.oldestUnackedMs},
        {"last_error", status.lastError},
        {"diagnostic_count", status.diagnosticCount},
    };
    if (status.accountAvatar) out["account_avatar"] = status.accountAvatar->toJson();
    return out;
}

std::string extensionLeaseToken(const Json &reply)
{
    const Json &value = muzaiten::native::getValue(reply, "lease");
    const std::string token = value.is_object()
        ? muzaiten::native::getString(value, "id")
        : muzaiten::native::getString(value).value_or(std::string{});
    if (token.empty() || token.size() > 512 || token.find('\0') != std::string::npos) return {};
    if (token.find("://") != std::string::npos || token.find('?') != std::string::npos
        || token.find('&') != std::string::npos) return {};
    std::size_t offset = 0;
    char32_t cp = 0;
    while (offset < token.size()) {
        offset += muzaiten::native::decodeUtf8(token, offset, cp);
        if (muzaiten::native::isUnicodeSpace(cp) || cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)) return {};
    }
    return token;
}

Json ExtensionSecretStatus::toJson() const
{
    const char *state = "unchecked";
    switch (health) {
    case ExtensionSecretHealth::Unchecked: state = "unchecked"; break;
    case ExtensionSecretHealth::Ready: state = "ready"; break;
    case ExtensionSecretHealth::Locked: state = "locked"; break;
    case ExtensionSecretHealth::Denied: state = "denied"; break;
    case ExtensionSecretHealth::Unavailable: state = "unavailable"; break;
    case ExtensionSecretHealth::ReadOnly: state = "read-only"; break;
    case ExtensionSecretHealth::Damaged: state = "damaged"; break;
    case ExtensionSecretHealth::Unsupported: state = "unsupported"; break;
    case ExtensionSecretHealth::AuthenticationFailed: state = "authentication-failed"; break;
    case ExtensionSecretHealth::WrongProfile: state = "wrong-profile"; break;
    }
    const bool session = backend == ExtensionSecretBackend::SessionMemory;
    return {{"backend", extensionSecretBackendName(backend)},
            {"state", state}, {"persistent", !session}};
}

Json ExtensionPlaylistDiffOp::toJson() const
{
    Json obj{{"op", op}};
    if (!ordering.empty()) obj["ordering"] = ordering;
    if (!item.empty()) obj["item"] = item;
    if (!occurrenceKey.empty()) obj["occurrence_key"] = occurrenceKey;
    if (!beforeOccurrenceKey.empty()) obj["before_occurrence_key"] = beforeOccurrenceKey;
    if (!afterOccurrenceKey.empty()) obj["after_occurrence_key"] = afterOccurrenceKey;
    if (!title.empty()) obj["title"] = title;
    if (!description.empty()) obj["description"] = description;
    if (!items.empty()) {
        obj["items"] = muzaiten::native::toJsonStringArray(items);
    }
    return obj;
}

Json ExtensionRadioSeed::toJson() const
{
    Json obj{{"kind", kind}};
    if (!id.empty()) obj["id"] = id;
    if (kind == "track") {
        Json trackObj{{"title", title}};
        if (!artist.empty()) trackObj["artist"] = artist;
        if (!album.empty()) trackObj["album"] = album;
        if (!isrc.empty()) trackObj["isrc"] = isrc;
        if (durationMs > 0) trackObj["duration_ms"] = durationMs;
        obj["track"] = std::move(trackObj);
    }
    return obj;
}
