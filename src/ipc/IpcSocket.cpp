#include "ipc/IpcSocket.h"

#include <QCryptographicHash>
#include <QDir>

namespace IpcSocket {

QString serverPath(const QString &stateDir)
{
    // The state dir is the per-instance identity: every override mechanism
    // (flags, env, --state-root, dev-state, config file) funnels through it.
    const QByteArray identity = stateDir.toUtf8();
    const QString hash = QString::fromLatin1(
        QCryptographicHash::hash(identity, QCryptographicHash::Sha1).toHex().left(8));

    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    const QString base = runtime.isEmpty() ? QDir::tempPath() : runtime;
    return QDir(base).filePath(QStringLiteral("muzaiten-%1.sock").arg(hash));
}

QString controlPath(const QString &stateDir)
{
    const auto runtime = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    return QDir(runtime.isEmpty() ? QDir::tempPath() : runtime).filePath(
        QStringLiteral("mzt-ctl-") + profileId(stateDir).left(24));
}

QString profileId(const QString &stateDir)
{
    return QString::fromLatin1(QCryptographicHash::hash(stateDir.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QString lockPath(const QString &stateDir)
{
    return QDir(stateDir).filePath(QStringLiteral("muzaiten.lock"));
}

QString desktopLockPath(const QString &stateDir)
{
    return QDir(stateDir).filePath(QStringLiteral("desktop.lock"));
}

} // namespace IpcSocket
