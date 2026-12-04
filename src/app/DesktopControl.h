#pragma once

#include "ipc/IpcServer.h"
#include <QObject>

// The profile owner answers lifecycle queries even while its runtime is opening stores.
class DesktopControl final : public QObject {
    Q_OBJECT
public:
    DesktopControl(QString stateDir, QString generation);
    bool listen();
signals:
    void shutdownRequested();
    void raiseRequested();
    void finished(int exitCode);
private:
    QJsonObject handle(const QString &command, const QJsonObject &args);
    QString m_stateDir;
    QString m_generation;
    IpcServer m_server;
};
