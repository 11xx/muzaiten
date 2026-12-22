#pragma once

#include <QStringList>

#include "native/Deadline.h"

namespace muzaiten::native {
class UnixClientSocket;
}

QString connectToDesktopOwner(muzaiten::native::UnixClientSocket &socket, const QString &stateDir,
                              const muzaiten::native::Deadline &deadline, bool wait);
int runDesktopControlCli(const QString &command, QStringList arguments, bool json);
