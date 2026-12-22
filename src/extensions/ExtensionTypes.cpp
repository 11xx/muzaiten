#include "extensions/ExtensionTypes.h"
#include "core/JsonQt.h"

namespace {
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

bool isLowerHexOfLength(QStringView s, qsizetype expectedLen) noexcept
{
    if (s.size() != expectedLen) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f'))) return false;
    }
    return true;
}
} // namespace

bool extensionPositiveInteger(const Json &value, qint64 &out)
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
    return {{"connection", jsonqt::jstr(id)}, {"generation", generation}};
}
QString ExtensionArtworkDescriptor::sha256Hex() const
{
    return (sha256 && sha256->size() == 32) ? QString::fromLatin1(sha256->toHex()) : QString{};
}
Json ExtensionArtworkDescriptor::toJson() const
{
    Json obj{{"ref", jsonqt::jstr(ref)}};
    if (const QString hex = sha256Hex(); !hex.isEmpty()) obj["sha256"] = jsonqt::jstr(hex);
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
    const QString ref = jsonqt::qstrVal(*refVal);
    if (ref.isEmpty() || ref.toUtf8().size() > 512 || !ref.isValidUtf16()
        || ref.contains(QChar::Null) || ref.contains(QStringLiteral("://"))) {
        return std::nullopt;
    }
    for (const QChar c : ref) {
        if (c.category() == QChar::Other_Control) return std::nullopt;
    }
    ExtensionArtworkDescriptor out;
    out.ref = ref;
    if (const Json *shaVal = muzaiten::native::findField(value, "sha256");
        shaVal != nullptr && !shaVal->is_null()) {
        if (!shaVal->is_string()) return std::nullopt;
        const QString hex = jsonqt::qstrVal(*shaVal);
        if (!isLowerHexOfLength(hex, 64)) return std::nullopt;
        out.sha256 = QByteArray::fromHex(hex.toLatin1());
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
    const QString id = jsonqt::qstr(object, "connection");
    qint64 generation = 0;
    if (id == QLatin1String("@extension") || !isLowerHexOfLength(id, 32)
        || !extensionPositiveInteger(jsonqt::fieldValue(object, "generation"), generation)) return {};
    return ExtensionConnectionRef{id, generation};
}
QString extensionReadinessName(ExtensionReadiness::State state)
{
    using State = ExtensionReadiness::State;
    switch (state) {
    case State::Ready: return QStringLiteral("ready");
    case State::NeedsSignIn: return QStringLiteral("needs-sign-in");
    case State::Degraded: return QStringLiteral("degraded");
    case State::Unavailable: return QStringLiteral("unavailable");
    }
    Q_UNREACHABLE();
}
std::optional<ExtensionReadiness::State> ExtensionReadiness::parseState(const QString &name)
{
    using State = ExtensionReadiness::State;
    for (const auto state : {State::Ready, State::NeedsSignIn, State::Degraded, State::Unavailable})
        if (extensionReadinessName(state) == name) return state;
    return {};
}

QString extensionStateName(ExtensionStatus::State state)
{
    switch (state) {
    case ExtensionStatus::State::Disabled: return QStringLiteral("disabled");
    case ExtensionStatus::State::NeedsApproval: return QStringLiteral("needs-approval");
    case ExtensionStatus::State::NeedsUpdate: return QStringLiteral("needs-update");
    case ExtensionStatus::State::Stopped: return QStringLiteral("stopped");
    case ExtensionStatus::State::Starting: return QStringLiteral("starting");
    case ExtensionStatus::State::Ready: return QStringLiteral("ready");
    case ExtensionStatus::State::NeedsSignIn: return QStringLiteral("needs-sign-in");
    case ExtensionStatus::State::NeedsAttention: return QStringLiteral("needs-attention");
    case ExtensionStatus::State::Crashed: return QStringLiteral("crashed");
    case ExtensionStatus::State::Refused: return QStringLiteral("refused");
    }
    return QStringLiteral("refused");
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
std::optional<ExtensionServiceItem> ExtensionStatus::serviceItemFor(QStringView subjectKind) const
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
        if ((entry.subjectKind == QLatin1String("recording") || entry.subjectKind == QLatin1String("track"))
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
    return {{"reason", jsonqt::jstr(lastError)},
            {"missing", jsonqt::toJsonStringArray(missingRequirements)}};
}

QString ExtensionStatus::compatibilityMessage() const
{
    return QStringLiteral("Needs an update (%1, %2)").arg(lastError, missingRequirements.join(QStringLiteral(", ")));
}

Json extensionStatusJson(const ExtensionStatus &status)
{
    Json actions = Json::array();
    for (const auto &a : status.actions) {
        Json actionObj{
            {"id", jsonqt::jstr(a.id)},
            {"label", jsonqt::jstr(a.label)},
            {"placement", jsonqt::jstr(a.placement)},
            {"input", jsonqt::jstr(a.input)},
        };
        if (a.catalogue.has_value()) {
            Json fields = Json::array();
            for (const auto &field : a.catalogue->fields) {
                fields.push_back(Json{
                    {"id", jsonqt::jstr(field.id)},
                    {"label", jsonqt::jstr(field.label)},
                });
            }
            actionObj["catalogue"] = Json{
                {"outcome", jsonqt::jstr(a.catalogue->outcome)},
                {"fields", std::move(fields)},
            };
        }
        actions.push_back(std::move(actionObj));
    }
    Json destinations = Json::array();
    for (const auto &d : status.destinations) {
        destinations.push_back(Json{{"id", jsonqt::jstr(d.id)}, {"label", jsonqt::jstr(d.label)}});
    }
    Json serviceItems = Json::object();
    for (const auto &entry : status.serviceItems) {
        Json itemObj{{"service", jsonqt::jstr(entry.service)}, {"item", jsonqt::jstr(entry.item)}};
        if (entry.playable.has_value()) itemObj["playable"] = *entry.playable;
        serviceItems[jsonqt::jstr(entry.subjectKind)] = std::move(itemObj);
    }
    Json readiness = Json::array();
    Json connections = Json::array();
    for (const auto &value : status.readiness) {
        Json row = value.connection ? value.connection->toJson() : Json::object();
        row["capability"] = jsonqt::jstr(value.capability);
        row["state"] = jsonqt::jstr(extensionReadinessName(value.state));
        if (!value.reason.isEmpty()) row["reason"] = jsonqt::jstr(value.reason);
        readiness.push_back(std::move(row));
    }
    for (const auto &value : status.connections) {
        Json row = value.ref.toJson();
        row["connected"] = value.connected;
        row["retired"] = value.retired;
        if (!value.accountLabel.isEmpty()) row["account_label"] = jsonqt::jstr(value.accountLabel);
        if (!value.accountHandle.isEmpty()) row["account_handle"] = jsonqt::jstr(value.accountHandle);
        if (value.accountAvatar) row["account_avatar"] = value.accountAvatar->toJson();
        row["work"] = Json{
            {"active", value.work.active},
            {"pending", value.work.pending ? Json(*value.work.pending) : Json(nullptr)},
            {"unknown", value.work.unknown ? Json(*value.work.unknown) : Json(nullptr)},
            {"next_wake_ms", value.work.nextWakeMs ? Json(value.work.nextWakeMs) : Json(nullptr)},
        };
        connections.push_back(std::move(row));
    }
    Json out{
        {"source", jsonqt::jstr(status.releaseSource)},
        {"trust", jsonqt::jstr(status.releaseTrust)},
        {"publisher_fingerprint", jsonqt::jstr(status.publisherFingerprint)},
        {"remote_version", jsonqt::jstr(status.remoteVersion)},
        {"release_hold", jsonqt::jstr(status.releaseHold)},
        {"auto_update", status.autoUpdate},
        {"auto_update_eligible", status.autoUpdateEligible},
        {"auto_update_reason", jsonqt::jstr(status.autoUpdateReason)},
        {"failed_version", jsonqt::jstr(status.failedVersion)},
        {"rollback_reason", jsonqt::jstr(status.rollbackReason)},
        {"id", jsonqt::jstr(status.id)},
        {"name", jsonqt::jstr(status.name)},
        {"recommendation_label", jsonqt::jstr(status.recommendationLabel)},
        {"version", jsonqt::jstr(status.version)},
        {"publisher", jsonqt::jstr(status.publisher)},
        {"executable", jsonqt::jstr(status.executable)},
        {"capabilities", jsonqt::toJsonStringArray(status.capabilities)},
        {"optional_capabilities", jsonqt::toJsonStringArray(status.optionalCapabilities)},
        {"available_optional", jsonqt::toJsonStringArray(status.availableOptional)},
        {"granted", jsonqt::toJsonStringArray(status.granted)},
        {"services", jsonqt::toJsonStringArray(status.services)},
        {"service_items", std::move(serviceItems)},
        {"streaming_capacity", status.streamingCapacity.toJson()},
        {"sign_in_available", status.signInAvailable},
        {"credential_cleanup_error", jsonqt::jstr(status.cleanupError)},
        {"credential_cleanup_pending", static_cast<qint64>(status.cleanupPending)},
        {"credential_cleanup_unindexed", static_cast<qint64>(status.cleanupUnindexed)},
        {"capabilities_changed", status.capabilitiesChanged ? Json(*status.capabilitiesChanged) : Json(nullptr)},
        {"update_available", status.updateAvailable},
        {"approved_version", jsonqt::jstr(status.approvedVersion)},
        {"has_migratable_session", status.hasMigratableSession},
        {"account_label", jsonqt::jstr(status.accountLabel)},
        {"account_handle", jsonqt::jstr(status.accountHandle)},
        {"readiness", std::move(readiness)},
        {"connections", std::move(connections)},
        {"compatibility", status.compatibilityJson()},
        {"enabled", extensionCanInvokeActions(status.state)},
        {"can_invoke_actions", extensionCanInvokeActions(status.state)},
        {"has_catalogue", status.granted.contains(QStringLiteral("catalogue"))},
        {"state", jsonqt::jstr(extensionStateName(status.state))},
        {"message", jsonqt::jstr(status.message)},
        {"actions", std::move(actions)},
        {"destinations", std::move(destinations)},
        {"outbox_backlog", status.outboxBacklog},
        {"oldest_unacked_ms", status.oldestUnackedMs},
        {"last_error", jsonqt::jstr(status.lastError)},
        {"diagnostic_count", status.diagnosticCount},
    };
    if (status.accountAvatar) out["account_avatar"] = status.accountAvatar->toJson();
    return out;
}

QString extensionSecretBackendName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("session-memory");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("passphrase");
    }
    Q_UNREACHABLE();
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
    return {{"backend", jsonqt::jstr(extensionSecretBackendName(backend))},
            {"state", state}, {"persistent", !session}};
}

QString extensionLeaseToken(const Json &reply)
{
    const Json &value = jsonqt::fieldValue(reply, "lease");
    const QString token = value.is_object() ? jsonqt::qstr(value, "id") : jsonqt::qstrVal(value);
    if (token.isEmpty() || token.toUtf8().size() > 512 || token.contains(QChar::Null)) return {};
    if (token.contains(QStringLiteral("://")) || token.contains(QLatin1Char('?'))
        || token.contains(QLatin1Char('&'))) return {};
    for (const QChar c : token) {
        if (c.isSpace() || c.category() == QChar::Other_Control) return {};
    }
    return token;
}
