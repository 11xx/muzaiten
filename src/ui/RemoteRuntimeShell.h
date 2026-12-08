#pragma once

#include "ipc/RuntimeIpcClient.h"

#include <QObject>
#include <QPointer>
#include <QString>

class QMenu;
class QSystemTrayIcon;
class QTimer;
class RemoteRuntimeWindow;

// Desktop shell that attaches to a standalone headless muzaiten-runtime over
// RuntimeIpcClient without opening SQLite stores or instantiating RuntimeHost.
class RemoteRuntimeShell final : public QObject {
    Q_OBJECT

public:
    explicit RemoteRuntimeShell(QObject *parent = nullptr);
    ~RemoteRuntimeShell() override;

    RuntimeIpcClient *client() const { return m_client; }
    RemoteRuntimeWindow *window() const { return m_window; }
    QString socketPath() const { return m_socketPath; }
    bool isReady() const { return m_initialReady; }

    void start(const QString &socketPath, const QString &generationId);

public slots:
    void showWindow();
    void hideToTray();
    void quit();
    void stopRuntimeAndQuit();

signals:
    void ready();
    void stopped(bool clean);

private:
    void setupTray();
    void updateTrayVisibility();
    void onClientReady();
    void onClientEvent(const QJsonObject &event);
    void onClientRebased(const QJsonObject &syncReply);
    void onClientDisconnected();
    void checkInitialReadiness();
    void scheduleReconnect();
    void scheduleQueueRefresh();

    RuntimeIpcClient *m_client = nullptr;
    QPointer<RemoteRuntimeWindow> m_window;
    QSystemTrayIcon *m_tray = nullptr;
    QMenu *m_trayMenu = nullptr;
    QTimer *m_reconnectTimer = nullptr;
    QTimer *m_queueRefreshTimer = nullptr;
    QTimer *m_positionTimer = nullptr;
    QTimer *m_stopTimeoutTimer = nullptr;

    QString m_socketPath;
    int m_reconnectDelayMs = 1000;
    bool m_initialReady = false;
    bool m_gotInitialInfo = false;
    bool m_gotInitialStatus = false;
    bool m_gotInitialQueue = false;
    bool m_quitting = false;
    bool m_stoppingRuntime = false;
    bool m_finished = false;
};
