#pragma once

#include <QStringList>

class QDeadlineTimer;
namespace muzaiten::native {
class UnixClientSocket;
}

QString connectToDesktopOwner(muzaiten::native::UnixClientSocket &socket, const QString &stateDir,
                              const QDeadlineTimer &deadline, bool wait);
int runDesktopControlCli(const QString &command, QStringList arguments, bool json);
