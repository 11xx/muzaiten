#pragma once

#include "core/AsyncResult.h"
#include "core/Track.h"
#include <QJsonObject>
#include <QMetaType>
#include <QStringList>
#include <optional>

struct ExtensionActionField {
    QString id, label;
    bool operator==(const ExtensionActionField &) const = default;
};
struct CatalogueInvocation {
    QString outcome;
    QVector<ExtensionActionField> fields;
    bool operator==(const CatalogueInvocation &) const = default;
};
struct ExtensionAction {
    QString id, label, placement, input;
    std::optional<CatalogueInvocation> catalogue = {};
    bool operator==(const ExtensionAction &) const = default;
};
struct ExtensionDestination {
    QString id, label;
    bool operator==(const ExtensionDestination &) const = default;
};
struct ExtensionConnectionRef {
    QString id;
    qint64 generation = 0;
    bool operator==(const ExtensionConnectionRef &) const = default;
    QJsonObject toJson() const;
    static std::optional<ExtensionConnectionRef> read(const QJsonObject &object);
};
struct ExtensionWorkStatus {
    int active = 0;
    std::optional<int> pending, unknown;
    qint64 nextWakeMs = 0;
};
struct ExtensionConnectionStatus {
    ExtensionConnectionRef ref;
    bool retired = false;
    bool connected = false;
    ExtensionWorkStatus work;
};
struct ExtensionReadiness {
    enum class State { Ready, NeedsSignIn, Degraded, Unavailable };
    QString capability;
    State state;
    std::optional<ExtensionConnectionRef> connection;
    QString reason;
    static std::optional<State> parseState(const QString &name);
};
QString extensionReadinessName(ExtensionReadiness::State state);
bool extensionPositiveInteger(const QJsonValue &value, qint64 &out);
inline constexpr qint64 extensionSafeInteger = 9007199254740991LL;
enum class ExtensionSecretBackend { Keyring, SessionMemory, Passphrase };
QString extensionSecretBackendName(ExtensionSecretBackend backend);
enum class ExtensionSecretHealth {
    Unchecked, Ready, Locked, Denied, Unavailable, ReadOnly, Damaged,
    Unsupported, AuthenticationFailed, WrongProfile
};
struct ExtensionSecretStatus {
    ExtensionSecretBackend backend = ExtensionSecretBackend::Keyring;
    ExtensionSecretHealth health = ExtensionSecretHealth::Unchecked;
    QJsonObject toJson() const;
};
struct ExtensionStatus {
    QString id, name, version, publisher, executable;
    QStringList capabilities, optionalCapabilities, availableOptional, granted;
    QVector<ExtensionReadiness> readiness;
    QVector<ExtensionConnectionStatus> connections;
    enum class State { Disabled, NeedsApproval, Stopped, Starting, Ready, NeedsAttention, Crashed, Refused };
    State state = State::Disabled;
    QString message;
    QVector<ExtensionAction> actions;
    QVector<ExtensionDestination> destinations;
    qint64 outboxBacklog = 0;
    qint64 oldestUnackedMs = 0; // Unix time of the oldest retained event, zero when empty.
    QString lastError;
    bool signInAvailable = false;
};
struct ActionResult {
    QString kind;
    QVector<Track> tracks;
    QString message;
};
QString extensionStateName(ExtensionStatus::State state);
// An enabled extension keeps its actions available while its helper is idle;
// invoking one starts the helper. Disabled, unapproved, crashed and refused
// entries cannot run actions.
bool extensionCanInvokeActions(ExtensionStatus::State state);
QJsonObject extensionStatusJson(const ExtensionStatus &status);
Q_DECLARE_METATYPE(ExtensionAction)
Q_DECLARE_METATYPE(ExtensionStatus)
Q_DECLARE_METATYPE(QVector<ExtensionStatus>)
Q_DECLARE_METATYPE(ActionResult)

// Return the validated process-scoped token from a media resolution reply.
QString extensionLeaseToken(const QJsonObject &reply);
