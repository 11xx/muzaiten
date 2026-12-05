#pragma once

#include <QStringList>

class QDeadlineTimer;
class QLocalSocket;

QString connectToDesktopOwner(QLocalSocket &socket, const QString &stateDir, const QDeadlineTimer &deadline, bool wait);
int runDesktopControlCli(const QString &command, QStringList arguments, bool json);
