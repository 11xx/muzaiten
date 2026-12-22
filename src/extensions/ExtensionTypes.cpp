#include "extensions/ExtensionTypes.h"
#include <QJsonArray>

namespace {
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

bool extensionPositiveInteger(const QJsonValue &value, qint64 &out)
{
    out = value.toInteger(-1);
    return out > 0 && out <= extensionSafeInteger;
}
QJsonObject ExtensionConnectionRef::toJson() const
{
    return {{QStringLiteral("connection"), id}, {QStringLiteral("generation"), generation}};
}
QString ExtensionArtworkDescriptor::sha256Hex() const
{
    return (sha256 && sha256->size() == 32) ? QString::fromLatin1(sha256->toHex()) : QString{};
}
QJsonObject ExtensionArtworkDescriptor::toJson() const
{
    QJsonObject obj{{QStringLiteral("ref"), ref}};
    if (const QString hex = sha256Hex(); !hex.isEmpty()) obj.insert(QStringLiteral("sha256"), hex);
    if (width && *width > 0) obj.insert(QStringLiteral("width"), *width);
    if (height && *height > 0) obj.insert(QStringLiteral("height"), *height);
    if (provisional) obj.insert(QStringLiteral("provisional"), true);
    return obj;
}
std::optional<ExtensionArtworkDescriptor> ExtensionArtworkDescriptor::parse(const QJsonValue &value)
{
    if (!value.isObject()) return std::nullopt;
    const QJsonObject obj = value.toObject();
    const QJsonValue refVal = obj.value(QStringLiteral("ref"));
    if (!refVal.isString()) return std::nullopt;
    const QString ref = refVal.toString();
    if (ref.isEmpty() || ref.toUtf8().size() > 512 || !ref.isValidUtf16()
        || ref.contains(QChar::Null) || ref.contains(QStringLiteral("://"))) {
        return std::nullopt;
    }
    for (const QChar c : ref) {
        if (c.category() == QChar::Other_Control) return std::nullopt;
    }
    ExtensionArtworkDescriptor out;
    out.ref = ref;
    if (const QJsonValue shaVal = obj.value(QStringLiteral("sha256"));
        !shaVal.isUndefined() && !shaVal.isNull()) {
        if (!shaVal.isString()) return std::nullopt;
        const QString hex = shaVal.toString();
        if (!isLowerHexOfLength(hex, 64)) return std::nullopt;
        out.sha256 = QByteArray::fromHex(hex.toLatin1());
    }
    const auto readDimension = [&](const QString &key, std::optional<int> &target) -> bool {
        const QJsonValue dimVal = obj.value(key);
        if (dimVal.isUndefined() || dimVal.isNull()) return true;
        if (!dimVal.isDouble()) return false;
        const double raw = dimVal.toDouble(-1.0);
        const qint64 n = dimVal.toInteger(-1);
        if (static_cast<double>(n) != raw || n <= 0 || n > 32768) return false;
        target = static_cast<int>(n);
        return true;
    };
    if (!readDimension(QStringLiteral("w"), out.width)
        || !readDimension(QStringLiteral("h"), out.height)
        || !readDimension(QStringLiteral("width"), out.width)
        || !readDimension(QStringLiteral("height"), out.height)) {
        return std::nullopt;
    }
    if (const QJsonValue provVal = obj.value(QStringLiteral("provisional"));
        !provVal.isUndefined() && !provVal.isNull()) {
        if (!provVal.isBool()) return std::nullopt;
        out.provisional = provVal.toBool();
    }
    return out;
}
std::optional<ExtensionConnectionRef> ExtensionConnectionRef::read(const QJsonObject &object)
{
    const QString id = object.value(QStringLiteral("connection")).toString();
    qint64 generation = 0;
    if (id == QLatin1String("@extension") || !isLowerHexOfLength(id, 32)
        || !extensionPositiveInteger(object.value(QStringLiteral("generation")), generation)) return {};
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

QJsonObject ExtensionStreamingCapacity::toJson() const
{
    return {{QStringLiteral("peak_live_leases"), peakLiveLeases},
            {QStringLiteral("concurrent_reads"), concurrentReads},
            {QStringLiteral("min_speculative_resolve_interval_ms"), minSpeculativeResolveIntervalMs},
            {QStringLiteral("max_prefetch_depth"), maxPrefetchDepth},
            {QStringLiteral("declared"), declared}};
}

QJsonObject ExtensionStatus::compatibilityJson() const
{
    if (state != State::NeedsUpdate) return {};
    return {{QStringLiteral("reason"), lastError},
            {QStringLiteral("missing"), QJsonArray::fromStringList(missingRequirements)}};
}

QString ExtensionStatus::compatibilityMessage() const
{
    return QStringLiteral("Needs an update (%1, %2)").arg(lastError, missingRequirements.join(QStringLiteral(", ")));
}

QJsonObject extensionStatusJson(const ExtensionStatus &status)
{
    QJsonArray actions;
    for (const auto &a : status.actions) {
        QJsonObject actionObj{
            {QStringLiteral("id"), a.id},
            {QStringLiteral("label"), a.label},
            {QStringLiteral("placement"), a.placement},
            {QStringLiteral("input"), a.input},
        };
        if (a.catalogue.has_value()) {
            QJsonArray fields;
            for (const auto &field : a.catalogue->fields) {
                fields.append(QJsonObject{
                    {QStringLiteral("id"), field.id},
                    {QStringLiteral("label"), field.label},
                });
            }
            actionObj.insert(QStringLiteral("catalogue"), QJsonObject{
                {QStringLiteral("outcome"), a.catalogue->outcome},
                {QStringLiteral("fields"), fields},
            });
        }
        actions.append(actionObj);
    }
    QJsonArray destinations;
    for (const auto &d : status.destinations) {
        destinations.append(QJsonObject{{QStringLiteral("id"), d.id}, {QStringLiteral("label"), d.label}});
    }
    QJsonObject serviceItems;
    for (const auto &entry : status.serviceItems) {
        QJsonObject itemObj{{QStringLiteral("service"), entry.service}, {QStringLiteral("item"), entry.item}};
        if (entry.playable.has_value()) itemObj.insert(QStringLiteral("playable"), *entry.playable);
        serviceItems.insert(entry.subjectKind, itemObj);
    }
    QJsonArray readiness, connections;
    for (const auto &value : status.readiness) {
        QJsonObject row = value.connection ? value.connection->toJson() : QJsonObject{};
        row.insert(QStringLiteral("capability"), value.capability);
        row.insert(QStringLiteral("state"), extensionReadinessName(value.state));
        if (!value.reason.isEmpty()) row.insert(QStringLiteral("reason"), value.reason);
        readiness.append(row);
    }
    for (const auto &value : status.connections) {
        auto row = value.ref.toJson();
        row.insert(QStringLiteral("connected"), value.connected);
        row.insert(QStringLiteral("retired"), value.retired);
        if (!value.accountLabel.isEmpty()) row.insert(QStringLiteral("account_label"), value.accountLabel);
        if (!value.accountHandle.isEmpty()) row.insert(QStringLiteral("account_handle"), value.accountHandle);
        if (value.accountAvatar) row.insert(QStringLiteral("account_avatar"), value.accountAvatar->toJson());
        row.insert(QStringLiteral("work"), QJsonObject{
            {QStringLiteral("active"), value.work.active},
            {QStringLiteral("pending"), value.work.pending ? QJsonValue(*value.work.pending) : QJsonValue()},
            {QStringLiteral("unknown"), value.work.unknown ? QJsonValue(*value.work.unknown) : QJsonValue()},
            {QStringLiteral("next_wake_ms"), value.work.nextWakeMs ? QJsonValue(value.work.nextWakeMs) : QJsonValue()}});
        connections.append(row);
    }
    QJsonObject out{{"source", status.releaseSource}, {"trust", status.releaseTrust},
            {"publisher_fingerprint", status.publisherFingerprint}, {"remote_version", status.remoteVersion},
            {"release_hold", status.releaseHold}, {"auto_update", status.autoUpdate},
            {"auto_update_eligible", status.autoUpdateEligible}, {"auto_update_reason", status.autoUpdateReason},
            {"failed_version", status.failedVersion}, {"rollback_reason", status.rollbackReason},
            {QStringLiteral("id"), status.id}, {QStringLiteral("name"), status.name},
            {QStringLiteral("recommendation_label"), status.recommendationLabel},
            {QStringLiteral("version"), status.version}, {QStringLiteral("publisher"), status.publisher},
            {QStringLiteral("executable"), status.executable},
            {QStringLiteral("capabilities"), QJsonArray::fromStringList(status.capabilities)},
            {QStringLiteral("optional_capabilities"), QJsonArray::fromStringList(status.optionalCapabilities)},
            {QStringLiteral("available_optional"), QJsonArray::fromStringList(status.availableOptional)},
            {QStringLiteral("granted"), QJsonArray::fromStringList(status.granted)},
            {QStringLiteral("services"), QJsonArray::fromStringList(status.services)},
            {QStringLiteral("service_items"), serviceItems},
            {QStringLiteral("streaming_capacity"), status.streamingCapacity.toJson()},
            {QStringLiteral("sign_in_available"), status.signInAvailable},
            {QStringLiteral("credential_cleanup_error"), status.cleanupError},
            {QStringLiteral("credential_cleanup_pending"), status.cleanupPending},
            {QStringLiteral("credential_cleanup_unindexed"), status.cleanupUnindexed},
            {QStringLiteral("capabilities_changed"), status.capabilitiesChanged ? QJsonValue(*status.capabilitiesChanged) : QJsonValue()},
            {QStringLiteral("update_available"), status.updateAvailable},
            {QStringLiteral("approved_version"), status.approvedVersion},
            {QStringLiteral("has_migratable_session"), status.hasMigratableSession},
            {QStringLiteral("account_label"), status.accountLabel},
            {QStringLiteral("account_handle"), status.accountHandle},
            {QStringLiteral("readiness"), readiness}, {QStringLiteral("connections"), connections},
            {QStringLiteral("compatibility"), status.compatibilityJson()},
            {QStringLiteral("enabled"), extensionCanInvokeActions(status.state)},
            {QStringLiteral("can_invoke_actions"), extensionCanInvokeActions(status.state)},
            {QStringLiteral("has_catalogue"), status.granted.contains(QStringLiteral("catalogue"))},
            {QStringLiteral("state"), extensionStateName(status.state)}, {QStringLiteral("message"), status.message},
            {QStringLiteral("actions"), actions}, {QStringLiteral("destinations"), destinations},
            {QStringLiteral("outbox_backlog"), status.outboxBacklog},
            {QStringLiteral("oldest_unacked_ms"), status.oldestUnackedMs}, {QStringLiteral("last_error"), status.lastError},
            {QStringLiteral("diagnostic_count"), status.diagnosticCount}};
    if (status.accountAvatar) out.insert(QStringLiteral("account_avatar"), status.accountAvatar->toJson());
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

QJsonObject ExtensionSecretStatus::toJson() const
{
    QString state;
    switch (health) {
    case ExtensionSecretHealth::Unchecked: state = QStringLiteral("unchecked"); break;
    case ExtensionSecretHealth::Ready: state = QStringLiteral("ready"); break;
    case ExtensionSecretHealth::Locked: state = QStringLiteral("locked"); break;
    case ExtensionSecretHealth::Denied: state = QStringLiteral("denied"); break;
    case ExtensionSecretHealth::Unavailable: state = QStringLiteral("unavailable"); break;
    case ExtensionSecretHealth::ReadOnly: state = QStringLiteral("read-only"); break;
    case ExtensionSecretHealth::Damaged: state = QStringLiteral("damaged"); break;
    case ExtensionSecretHealth::Unsupported: state = QStringLiteral("unsupported"); break;
    case ExtensionSecretHealth::AuthenticationFailed: state = QStringLiteral("authentication-failed"); break;
    case ExtensionSecretHealth::WrongProfile: state = QStringLiteral("wrong-profile"); break;
    }
    const bool session = backend == ExtensionSecretBackend::SessionMemory;
    return {{QStringLiteral("backend"), extensionSecretBackendName(backend)},
            {QStringLiteral("state"), state}, {QStringLiteral("persistent"), !session}};
}

QString extensionLeaseToken(const QJsonObject &reply)
{
    const auto value = reply.value(QStringLiteral("lease"));
    const auto token = value.isObject() ? value.toObject().value(QStringLiteral("id")).toString() : value.toString();
    if (token.isEmpty() || token.toUtf8().size() > 512 || token.contains(QChar::Null)) return {};
    if (token.contains(QStringLiteral("://")) || token.contains(QLatin1Char('?'))
        || token.contains(QLatin1Char('&'))) return {};
    for (const QChar c : token) {
        if (c.isSpace() || c.category() == QChar::Other_Control) return {};
    }
    return token;
}
