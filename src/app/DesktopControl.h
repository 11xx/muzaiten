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
    bool listenRemote(QString runtimeSocket = {});
    bool isRemoteRuntime() const { return m_remoteRuntime; }
    QString runtimeSocket() const { return m_runtimeSocket; }
    void setGeneration(QString generation) { m_generation = std::move(generation); }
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
    QString m_runtimeSocket;
    bool m_remoteRuntime = false;
    IpcServer m_server;
};
