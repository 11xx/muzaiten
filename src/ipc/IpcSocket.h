#pragma once

#include <QString>

// Shared between the app's IpcServer and the muzaiten client so both sides
// derive the same socket path from the same state-resolution rules (AppPaths).
namespace IpcSocket {

// Linux sockaddr_un::sun_path is 108 bytes including NUL (max 107 bytes).
// Auto-derived paths stay under 107 bytes; longer natural paths switch to a
// deterministic private directory under /tmp shared identically with Umber.
constexpr qsizetype kMaxUnixSocketPathBytes = 107;
constexpr qsizetype kMaxAutoSocketPathBytes = 106;

// Local socket path for this state root: a muzaiten instance running against a
// different state root (dev-state, agent-state, ...) gets a different socket,
// so a ctl invocation only ever talks to the instance sharing its environment.
QString serverPath(const QString &stateDir);
QString controlPath(const QString &stateDir);
QString profileId(const QString &stateDir);
QString lockPath(const QString &stateDir);
QString desktopLockPath(const QString &stateDir);

// Validates that socketPath fits in sockaddr_un::sun_path.
bool validateSocketPath(const QString &socketPath, QString *error = nullptr);
// Validates socketPath and creates/verifies the private fallback directory
// (mode 0700, owned by geteuid(), rejecting symlinks) when socketPath uses it.
bool ensureSocketDirectory(const QString &socketPath, QString *error = nullptr);

} // namespace IpcSocket
