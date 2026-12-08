#include "ui/RemoteRuntimeShell.h"

#include "core/StartupTiming.h"
#include "ui/RemoteRuntimeWindow.h"

#include <QAction>
#include <QApplication>
#include <QJsonObject>
#include <QMenu>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QUuid>

#include <algorithm>

RemoteRuntimeShell::RemoteRuntimeShell(QObject *parent)
    : QObject(parent)
    , m_client(new RuntimeIpcClient(this))
    , m_reconnectTimer(new QTimer(this))
    , m_queueRefreshTimer(new QTimer(this))
    , m_positionTimer(new QTimer(this))
    , m_stopTimeoutTimer(new QTimer(this))
{
    qApp->setQuitOnLastWindowClosed(false);

    const QString persistentId = QStringLiteral("desktop-remote-%1")
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    RuntimeIpcClient::Options opts;
    opts.clientId = persistentId;
    opts.actorId = persistentId;
    opts.accessTier = muzaiten::AccessTier::Administrative;
    opts.interactive = true;
    opts.autoSubscribe = true;
    opts.subscribeDomains = {
        QStringLiteral("queue"),
        QStringLiteral("playback"),
        QStringLiteral("milestones"),
        QStringLiteral("prompts"),
    };
    opts.autoAckEvents = true;
    opts.autoRebaseOnRequired = true;
    opts.rebaseSliceOffset = 0;
    opts.rebaseSliceLimit = 100;
    opts.rebaseSliceAroundCurrent = true;
    m_client->setOptions(std::move(opts));

    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this] {
        if (m_quitting || m_socketPath.isEmpty()) return;
        if (m_window) {
            m_window->applyConnectionState(RuntimeIpcClient::State::Connecting,
                                           QStringLiteral("Reconnecting to runtime..."));
        }
        m_client->reconnect();
    });

    m_queueRefreshTimer->setSingleShot(true);
    m_queueRefreshTimer->setInterval(60);
    connect(m_queueRefreshTimer, &QTimer::timeout, this, [this] {
        if (!m_quitting && m_window && m_client->isReady()) {
            m_window->requestQueueRefresh(false);
        }
    });

    m_positionTimer->setInterval(1000);
    connect(m_positionTimer, &QTimer::timeout, this, [this] {
        if (m_quitting || !m_window || !m_window->isVisible() || !m_window->isPlaying() || !m_client->isReady()) {
            return;
        }
        m_client->requestStatus([this](const QJsonObject &reply) {
            if (!m_quitting && m_window && reply.value(QStringLiteral("ok")).toBool()) {
                m_window->applyStatus(reply);
            }
        });
    });

    m_stopTimeoutTimer->setSingleShot(true);
    m_stopTimeoutTimer->setInterval(8000);
    connect(m_stopTimeoutTimer, &QTimer::timeout, this, [this] {
        m_stoppingRuntime = false;
        quit();
    });

    connect(m_client, &RuntimeIpcClient::stateChanged, this, [this](RuntimeIpcClient::State state) {
        if (m_window) {
            m_window->applyConnectionState(state);
        }
    });
    connect(m_client, &RuntimeIpcClient::ready, this, &RemoteRuntimeShell::onClientReady);
    connect(m_client, &RuntimeIpcClient::eventReceived, this, &RemoteRuntimeShell::onClientEvent);
    connect(m_client, &RuntimeIpcClient::rebased, this, &RemoteRuntimeShell::onClientRebased);
    connect(m_client, &RuntimeIpcClient::rebaseFailed, this, [this](const QString &, const QString &err) {
        if (m_window) {
            m_window->showNotice(QStringLiteral("Runtime rebase failed: %1").arg(err));
        }
    });
    connect(m_client, &RuntimeIpcClient::handshakeFailed, this, [this](const QString &, const QString &err) {
        if (m_window) {
            m_window->applyConnectionState(RuntimeIpcClient::State::Disconnected,
                                           QStringLiteral("Handshake failed: %1").arg(err));
        }
        scheduleReconnect();
    });
    connect(m_client, &RuntimeIpcClient::transportError, this, [this](const QString &err) {
        if (m_window && !m_quitting) {
            m_window->applyConnectionState(RuntimeIpcClient::State::Disconnected, err);
        }
    });
    connect(m_client, &RuntimeIpcClient::disconnected, this, &RemoteRuntimeShell::onClientDisconnected);

    if (qApp->property("muzaiten.trayEnabled").toBool()) {
        setupTray();
    }
}

RemoteRuntimeShell::~RemoteRuntimeShell()
{
    delete m_window;
    delete m_trayMenu;
}

void RemoteRuntimeShell::setupTray()
{
    m_tray = new QSystemTrayIcon(this);
    m_trayMenu = new QMenu();
    m_tray->setIcon(qApp->windowIcon());
    m_tray->setToolTip(QStringLiteral("muzaiten (Remote Runtime)"));

    m_trayMenu->addAction(QStringLiteral("Show muzaiten"), this, &RemoteRuntimeShell::showWindow);
    m_trayMenu->addAction(QStringLiteral("Play / pause"), this, [this] {
        if (m_client->isReady()) m_client->sendCommand(QStringLiteral("play-pause"));
    });
    m_trayMenu->addAction(QStringLiteral("Next"), this, [this] {
        if (m_client->isReady()) m_client->sendCommand(QStringLiteral("next"));
    });
    m_trayMenu->addAction(QStringLiteral("Previous"), this, [this] {
        if (m_client->isReady()) m_client->sendCommand(QStringLiteral("prev"));
    });
    m_trayMenu->addAction(QStringLiteral("Stop"), this, [this] {
        if (m_client->isReady()) m_client->sendCommand(QStringLiteral("stop"));
    });
    m_trayMenu->addSeparator();
    m_trayMenu->addAction(QStringLiteral("Detach and Quit"), this, &RemoteRuntimeShell::quit);
    m_tray->setContextMenu(m_trayMenu);

    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
            showWindow();
        } else if (reason == QSystemTrayIcon::MiddleClick && m_client->isReady()) {
            m_client->sendCommand(QStringLiteral("play-pause"));
        }
    });
}

void RemoteRuntimeShell::updateTrayVisibility()
{
    if (!m_tray) return;
    m_tray->setVisible(!m_quitting && (!m_window || !m_window->isVisible()));
}

void RemoteRuntimeShell::start(const QString &socketPath, const QString &generationId)
{
    m_socketPath = socketPath;
    if (!generationId.isEmpty()) {
        m_client->setStoreGeneration(generationId, /*requireGeneration=*/true);
    }
    showWindow();
    m_client->connectToSocket(m_socketPath);
    m_positionTimer->start();
}

void RemoteRuntimeShell::showWindow()
{
    if (m_quitting) return;
    if (!m_window) {
        m_window = new RemoteRuntimeWindow(m_client);
        StartupTiming::mark("window_constructed");
        m_window->setCloseHandler([this] {
            const bool trayAvailable = m_tray && (qApp->property("muzaiten.trayForced").toBool()
                || QSystemTrayIcon::isSystemTrayAvailable());
            if (trayAvailable) {
                hideToTray();
            } else {
                quit();
            }
        });
        connect(m_window, &RemoteRuntimeWindow::reconnectRequested, this, [this] {
            m_reconnectTimer->stop();
            m_reconnectDelayMs = 1000;
            m_client->reconnect();
        });
        connect(m_window, &RemoteRuntimeWindow::detachAndQuitRequested, this, &RemoteRuntimeShell::quit);
        connect(m_window, &RemoteRuntimeWindow::stopRuntimeAndQuitRequested, this, &RemoteRuntimeShell::stopRuntimeAndQuit);
    }
    if (m_window->isMinimized()) {
        m_window->setWindowState(m_window->windowState() & ~Qt::WindowMinimized);
    }
    StartupTiming::mark("show_start");
    m_window->show();
    StartupTiming::mark("show_done");
    if (m_quitting || !m_window) return;
    m_window->raise();
    m_window->activateWindow();
    updateTrayVisibility();
}

void RemoteRuntimeShell::hideToTray()
{
    if (m_window) {
        m_window->hide();
    }
    updateTrayVisibility();
}

void RemoteRuntimeShell::onClientReady()
{
    m_reconnectTimer->stop();
    m_reconnectDelayMs = 1000;
    if (m_window) {
        m_window->applyConnectionState(RuntimeIpcClient::State::Ready, QStringLiteral("Connected to runtime."));
    }

    m_client->requestRuntimeInfo([this](const QJsonObject &reply) {
        if (!m_quitting && m_window && reply.value(QStringLiteral("ok")).toBool()) {
            m_window->applyRuntimeInfo(reply);
        }
        m_gotInitialInfo = true;
        checkInitialReadiness();
    });

    m_client->requestStatus([this](const QJsonObject &reply) {
        if (!m_quitting && m_window && reply.value(QStringLiteral("ok")).toBool()) {
            m_window->applyStatus(reply);
        }
        m_gotInitialStatus = true;
        checkInitialReadiness();
    });

    const int offset = m_window ? m_window->currentSliceOffset() : 0;
    const int pageSize = m_window ? m_window->slicePageSize() : 100;
    m_client->requestQueueSlice(offset, pageSize, !m_initialReady, [this](const QJsonObject &reply) {
        if (!m_quitting && m_window && reply.value(QStringLiteral("ok")).toBool()) {
            m_window->applyQueueSlice(reply);
        }
        m_gotInitialQueue = true;
        checkInitialReadiness();
    });
}

void RemoteRuntimeShell::checkInitialReadiness()
{
    if (m_initialReady || m_quitting) {
        return;
    }
    if (m_gotInitialInfo && m_gotInitialStatus && m_gotInitialQueue) {
        m_initialReady = true;
        StartupTiming::mark("runtime_ready");
        emit ready();
    }
}

void RemoteRuntimeShell::onClientEvent(const QJsonObject &event)
{
    if (m_quitting || !m_window) return;
    const QString type = event.value(QStringLiteral("type")).toString();
    const QString domain = event.value(QStringLiteral("domain")).toString();

    if (type == QLatin1String("delta")) {
        if (event.contains(QStringLiteral("status")) && event.value(QStringLiteral("status")).isObject()) {
            m_window->applyStatus(event.value(QStringLiteral("status")).toObject());
        }
        if (domain == QLatin1String("queue")) {
            scheduleQueueRefresh();
        }
    } else if (type == QLatin1String("milestone")) {
        const QString stage = event.value(QStringLiteral("stage")).toString();
        if (stage == QLatin1String("failed")) {
            const QString err = event.value(QStringLiteral("error")).toString();
            if (!err.isEmpty()) {
                m_window->showNotice(QStringLiteral("Playback failed: %1").arg(err));
            }
        }
    }
}

void RemoteRuntimeShell::onClientRebased(const QJsonObject &syncReply)
{
    if (m_quitting || !m_window) return;
    if (syncReply.contains(QStringLiteral("status")) && syncReply.value(QStringLiteral("status")).isObject()) {
        m_window->applyStatus(syncReply.value(QStringLiteral("status")).toObject());
    }
    if (syncReply.contains(QStringLiteral("queue")) && syncReply.value(QStringLiteral("queue")).isObject()) {
        m_window->applyQueueSlice(syncReply.value(QStringLiteral("queue")).toObject());
    }
    m_window->showNotice(QStringLiteral("Synchronized with runtime after rebase."));
}

void RemoteRuntimeShell::onClientDisconnected()
{
    if (m_stoppingRuntime) {
        m_stoppingRuntime = false;
        m_stopTimeoutTimer->stop();
        quit();
        return;
    }
    if (m_quitting) {
        return;
    }
    if (m_window) {
        m_window->applyConnectionState(RuntimeIpcClient::State::Disconnected,
                                       QStringLiteral("Runtime disconnected; waiting to reconnect."));
    }
    scheduleReconnect();
}

void RemoteRuntimeShell::scheduleReconnect()
{
    if (m_quitting || m_stoppingRuntime || m_socketPath.isEmpty()) {
        return;
    }
    if (!m_reconnectTimer->isActive()) {
        m_reconnectTimer->start(m_reconnectDelayMs);
        m_reconnectDelayMs = std::min(5000, m_reconnectDelayMs * 2);
    }
}

void RemoteRuntimeShell::scheduleQueueRefresh()
{
    if (!m_quitting && !m_queueRefreshTimer->isActive()) {
        m_queueRefreshTimer->start();
    }
}

void RemoteRuntimeShell::stopRuntimeAndQuit()
{
    if (m_quitting || m_stoppingRuntime) return;
    if (!m_client->isReady()) {
        quit();
        return;
    }
    m_stoppingRuntime = true;
    m_reconnectTimer->stop();
    m_stopTimeoutTimer->start();
    m_client->requestRuntimeShutdown(/*wait=*/true, [this](const QJsonObject &) {
        m_stoppingRuntime = false;
        m_stopTimeoutTimer->stop();
        quit();
    });
}

void RemoteRuntimeShell::quit()
{
    if (m_quitting) return;
    m_quitting = true;
    StartupTiming::mark("shutdown_requested");
    m_reconnectTimer->stop();
    m_queueRefreshTimer->stop();
    m_positionTimer->stop();
    m_stopTimeoutTimer->stop();

    // Detach cleanly from the runtime socket without stopping muzaiten-runtime.
    m_client->disconnectFromRuntime();

    if (m_tray) {
        m_tray->hide();
    }
    if (m_window) {
        m_window->hide();
        m_window->deleteLater();
        m_window = nullptr;
    }
    if (!m_finished) {
        m_finished = true;
        QMetaObject::invokeMethod(this, [this] { emit stopped(true); }, Qt::QueuedConnection);
    }
}
