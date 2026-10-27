#include "extensions/ExtensionTypes.h"
#include <QJsonArray>

QString extensionStateName(ExtensionStatus::State state)
{
    switch (state) {
    case ExtensionStatus::State::Disabled: return QStringLiteral("disabled");
    case ExtensionStatus::State::NeedsApproval: return QStringLiteral("needs-approval");
    case ExtensionStatus::State::Stopped: return QStringLiteral("stopped");
    case ExtensionStatus::State::Starting: return QStringLiteral("starting");
    case ExtensionStatus::State::Ready: return QStringLiteral("ready");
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
    case ExtensionStatus::State::Crashed:
    case ExtensionStatus::State::Refused:
        return false;
    case ExtensionStatus::State::Stopped:
    case ExtensionStatus::State::Starting:
    case ExtensionStatus::State::Ready:
    case ExtensionStatus::State::NeedsAttention:
        return true;
    }
    return false;
}
QJsonObject extensionStatusJson(const ExtensionStatus &status)
{
    QJsonArray actions;
    for (const auto &a : status.actions)
        actions.append(QJsonObject{{QStringLiteral("id"), a.id}, {QStringLiteral("label"), a.label},
                                   {QStringLiteral("placement"), a.placement}, {QStringLiteral("input"), a.input}});
    return {{QStringLiteral("id"), status.id}, {QStringLiteral("name"), status.name},
            {QStringLiteral("version"), status.version}, {QStringLiteral("publisher"), status.publisher},
            {QStringLiteral("executable"), status.executable},
            {QStringLiteral("capabilities"), QJsonArray::fromStringList(status.capabilities)},
            {QStringLiteral("state"), extensionStateName(status.state)}, {QStringLiteral("message"), status.message},
            {QStringLiteral("actions"), actions}, {QStringLiteral("outbox_backlog"), status.outboxBacklog},
            {QStringLiteral("oldest_unacked_ms"), status.oldestUnackedMs}, {QStringLiteral("last_error"), status.lastError}};
}
