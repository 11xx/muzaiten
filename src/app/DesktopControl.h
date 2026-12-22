#pragma once

#include "ipc/IpcServer.h"
#include "native/Json.h"
#include "native/Signal.h"
#include <functional>

// The profile owner answers lifecycle queries even while its runtime is opening stores.
class DesktopControl final {
public:
    DesktopControl(QString stateDir, QString generation);
    bool listen();
    bool listenRemote(QString runtimeSocket = {});
    bool isRemoteRuntime() const { return m_remoteRuntime; }
    QString runtimeSocket() const { return m_runtimeSocket; }
    void setGeneration(QString generation) { m_generation = std::move(generation); }
    std::function<muzaiten::native::Json()> uiState;
    std::function<bool(const QString &)> navigate;

    muzaiten::native::Signal<> shutdownRequested;
    muzaiten::native::Signal<> raiseRequested;
    muzaiten::native::Signal<int> finished;

private:
    muzaiten::native::Json handle(const QString &command, const muzaiten::native::Json &args);
    QString m_stateDir;
    QString m_generation;
    QString m_runtimeSocket;
    bool m_remoteRuntime = false;
    IpcServer m_server;
    muzaiten::native::AliveGuard m_alive;
};
