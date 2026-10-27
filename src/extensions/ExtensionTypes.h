#pragma once

#include "core/AsyncResult.h"
#include "core/Track.h"
#include <QJsonObject>
#include <QMetaType>
#include <QStringList>

struct ExtensionAction {
    QString id, label, placement, input;
};
struct ExtensionStatus {
    QString id, name, version, publisher, executable;
    QStringList capabilities;
    enum class State { Disabled, NeedsApproval, Stopped, Starting, Ready, NeedsAttention, Crashed, Refused };
    State state = State::Disabled;
    QString message;
    QVector<ExtensionAction> actions;
    qint64 outboxBacklog = 0;
    qint64 oldestUnackedMs = 0; // Unix time of the oldest retained event, zero when empty.
    QString lastError;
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
