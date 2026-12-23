#pragma once

#include "ipc/IpcServer.h"
#include "native/JsonFwd.h"
#include "native/Signal.h"

#include <functional>
#include <string>

// The profile owner answers lifecycle queries even while its runtime is opening stores.
class DesktopControl final {
public:
    DesktopControl(std::string stateDir, std::string generation);
    bool listen();
    bool listenRemote(std::string runtimeSocket = {});
    bool isRemoteRuntime() const { return m_remoteRuntime; }
    std::string runtimeSocket() const { return m_runtimeSocket; }
    void setGeneration(std::string generation) { m_generation = std::move(generation); }
    std::function<muzaiten::native::Json()> uiState;
    std::function<bool(const std::string &)> navigate;

    muzaiten::native::Signal<> shutdownRequested;
    muzaiten::native::Signal<> raiseRequested;
    muzaiten::native::Signal<int> finished;

private:
    muzaiten::native::Json handle(const std::string &command, const muzaiten::native::Json &args);
    std::string m_stateDir;
    std::string m_generation;
    std::string m_runtimeSocket;
    bool m_remoteRuntime = false;
    IpcServer m_server;
    muzaiten::native::AliveGuard m_alive;
};
