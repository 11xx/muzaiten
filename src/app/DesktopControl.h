#pragma once

#include "ipc/IpcServer.h"
#include <QObject>
#include <functional>

// The profile owner answers lifecycle queries even while its runtime is opening stores.
class DesktopControl final : public QObject {
    Q_OBJECT
public:
    DesktopControl(QString stateDir, QString generation);
    bool listen();
    std::function<QJsonObject()> uiState;
    std::function<bool(const QString &)> navigate;
signals:
    void shutdownRequested();
    void raiseRequested();
    void finished(int exitCode);
private:
    QJsonObject handle(const QString &command, const QJsonObject &args);
    QString m_stateDir;
    QString m_generation;
    IpcServer m_server;
};
