#include "ipc/IpcSocket.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace IpcSocket {

namespace {

#ifdef Q_OS_UNIX
static_assert(sizeof(sockaddr_un::sun_path) - 1 == static_cast<size_t>(kMaxUnixSocketPathBytes));
#endif

QString runtimeSocketBase()
{
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    if (!runtime.isEmpty()) {
        return QDir::cleanPath(runtime);
    }
    return {};
}

QString fallbackSocketPath(const QString &stateDir, const char *leafName)
{
    const QString hash = profileId(stateDir).left(16);
#ifdef Q_OS_UNIX
    const auto uid = static_cast<qulonglong>(::geteuid());
#else
    const qulonglong uid = 0;
#endif
    return QStringLiteral("/tmp/mzt-%1-%2/%3")
        .arg(QString::number(uid), hash, QString::fromLatin1(leafName));
}

bool isPrivateFallbackDir(const QByteArray &parentDir)
{
    constexpr QByteArrayView prefix("/tmp/mzt-");
    if (!parentDir.startsWith(prefix) || parentDir.size() <= prefix.size()) {
        return false;
    }
    return parentDir.indexOf('/', prefix.size()) < 0;
}

} // namespace

QString serverPath(const QString &stateDir)
{
    // The state dir is the per-instance identity: every override mechanism
    // (flags, env, --state-root, dev-state, config file) funnels through it.
    const QByteArray identity = stateDir.toUtf8();
    const QString hash = QString::fromLatin1(
        QCryptographicHash::hash(identity, QCryptographicHash::Sha1).toHex().left(8));

    const QString base = runtimeSocketBase();
    if (!base.isEmpty()) {
        const QString natural = QDir(base).filePath(QStringLiteral("muzaiten-%1.sock").arg(hash));
        if (QFile::encodeName(natural).size() <= kMaxAutoSocketPathBytes) {
            return natural;
        }
    }
    return fallbackSocketPath(stateDir, "r.sock");
}

QString controlPath(const QString &stateDir)
{
    const QString base = runtimeSocketBase();
    if (!base.isEmpty()) {
        const QString natural = QDir(base).filePath(
            QStringLiteral("mzt-ctl-") + profileId(stateDir).left(24));
        if (QFile::encodeName(natural).size() <= kMaxAutoSocketPathBytes) {
            return natural;
        }
    }
    return fallbackSocketPath(stateDir, "c.sock");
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

bool validateSocketPath(const QString &socketPath, QString *error)
{
    const QString trimmed = socketPath.trimmed();
    if (trimmed.isEmpty()) {
        if (error) *error = QStringLiteral("IPC socket path is empty");
        return false;
    }
    const QByteArray encoded = QFile::encodeName(trimmed);
    if (encoded.contains('\0')) {
        if (error) *error = QStringLiteral("IPC socket path contains an embedded NUL byte");
        return false;
    }
    if (encoded.size() > kMaxUnixSocketPathBytes) {
        if (error) {
            *error = QStringLiteral("IPC socket path exceeds the %1-byte Unix socket limit (%2 bytes): %3")
                         .arg(kMaxUnixSocketPathBytes)
                         .arg(encoded.size())
                         .arg(trimmed);
        }
        return false;
    }
    return true;
}

bool ensureSocketDirectory(const QString &socketPath, QString *error)
{
    if (!validateSocketPath(socketPath, error)) {
        return false;
    }
#ifdef Q_OS_UNIX
    const QByteArray encoded = QFile::encodeName(socketPath.trimmed());
    const qsizetype slash = encoded.lastIndexOf('/');
    if (slash <= 0) {
        return true;
    }
    const QByteArray parentDir = encoded.left(slash);
    if (!isPrivateFallbackDir(parentDir)) {
        return true;
    }

    if (::mkdir(parentDir.constData(), 0700) != 0 && errno != EEXIST) {
        if (error) {
            *error = QStringLiteral("Could not create private socket directory %1: %2")
                         .arg(QFile::decodeName(parentDir), QString::fromLocal8Bit(std::strerror(errno)));
        }
        return false;
    }

    const int fd = ::open(parentDir.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (error) {
            *error = QStringLiteral("Refusing unsafe or unavailable private socket directory %1: %2")
                         .arg(QFile::decodeName(parentDir), QString::fromLocal8Bit(std::strerror(errno)));
        }
        return false;
    }
    struct stat st {};
    const bool statOk = ::fstat(fd, &st) == 0;
    if (!statOk) {
        const int err = errno;
        ::close(fd);
        if (error) {
            *error = QStringLiteral("Could not inspect private socket directory %1: %2")
                         .arg(QFile::decodeName(parentDir), QString::fromLocal8Bit(std::strerror(err)));
        }
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        ::close(fd);
        if (error) {
            *error = QStringLiteral("Refusing private socket directory not owned by current user: %1")
                         .arg(QFile::decodeName(parentDir));
        }
        return false;
    }
    if ((st.st_mode & 0777) != 0700) {
        if (::fchmod(fd, 0700) != 0 || ::fstat(fd, &st) != 0 || (st.st_mode & 0077) != 0) {
            ::close(fd);
            if (error) {
                *error = QStringLiteral("Refusing private socket directory with non-private permissions: %1")
                             .arg(QFile::decodeName(parentDir));
            }
            return false;
        }
    }
    ::close(fd);
#endif
    return true;
}

} // namespace IpcSocket
