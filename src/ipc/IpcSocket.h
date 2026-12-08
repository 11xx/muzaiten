#pragma once

#include <QString>

// Shared between the app's IpcServer and the muzaiten client so both sides
// derive the same socket path from the same state-resolution rules (AppPaths).
namespace IpcSocket {

// Local socket path for this state root: a muzaiten instance running against a
// different state root (dev-state, agent-state, ...) gets a different socket,
// so a ctl invocation only ever talks to the instance sharing its environment.
QString serverPath(const QString &stateDir);
QString controlPath(const QString &stateDir);
QString profileId(const QString &stateDir);
QString lockPath(const QString &stateDir);
QString desktopLockPath(const QString &stateDir);

} // namespace IpcSocket
