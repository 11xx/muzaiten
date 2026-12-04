#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include <mutex>


#include <QJsonDocument>
#include <QJsonParseError>
#include <QLockFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QSet>

#include <utility>

#ifdef Q_OS_UNIX
#include <poll.h>
#endif

namespace {

// The desktop holds the profile lock across runtime startup, retries and teardown.
std::mutex ownerMutex;
QSet<QString> desktopOwners;

// Each newline-delimited request has a bounded buffer.
constexpr qsizetype maxRequestBytes = 64 * 1024;

QByteArray encodeReply(QJsonObject payload)
{
    const QString error = payload.take(QStringLiteral("error")).toString();
    payload.insert(QStringLiteral("ok"), error.isEmpty());
    if (!error.isEmpty()) {
        payload.insert(QStringLiteral("error"), error);
    }
    return QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n';
}

QJsonObject errorPayload(const QString &message)
{
    return {{QStringLiteral("error"), message}};
}

} // namespace

IpcServer::IpcServer(QObject *parent)
    : QObject(parent)
    , m_server(new QLocalServer(this))
{
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    connect(m_server, &QLocalServer::newConnection, this, &IpcServer::onNewConnection);
}

IpcServer::~IpcServer()
{
    const std::lock_guard lock(ownerMutex);
    m_server->close();
    if (!m_desktopState.isEmpty()) desktopOwners.remove(m_desktopState);
}

bool IpcServer::listenForDesktop(const QString &stateDir)
{
    const std::lock_guard lock(ownerMutex);
    if (!listen(IpcSocket::controlPath(stateDir), IpcSocket::lockPath(stateDir))) return false;
    m_desktopState = stateDir;
    desktopOwners.insert(stateDir);
    return true;
}

bool IpcServer::listenForRuntime(const QString &stateDir)
{
    const std::lock_guard lock(ownerMutex);
    return listen(IpcSocket::serverPath(stateDir),
        desktopOwners.contains(stateDir) ? QString{} : IpcSocket::lockPath(stateDir));
}

void IpcServer::setHandler(Handler handler)
{
    m_handler = std::move(handler);
}

IpcServer::Reply IpcServer::deferReply(DisconnectHandler onDisconnect)
{
    if (m_handlerCall == nullptr) {
        return {};
    }
    const auto order = m_replyOrder.find(m_handlerCall->socket);
    if (order == m_replyOrder.end()) {
        return {};
    }
    m_handlerCall->deferred = true;
    if (onDisconnect) {
        order->disconnectHandlers.insert(m_handlerCall->request, std::move(onDisconnect));
    }
    return [server = QPointer<IpcServer>(this), socket = QPointer<QLocalSocket>(m_handlerCall->socket),
            request = m_handlerCall->request](const QJsonObject &payload) {
        if (server.isNull() || socket.isNull()) {
            return;
        }
        server->answer(socket, request, encodeReply(payload));
    };
}

QObject *IpcServer::requester() const
{
    return m_handlerCall ? m_handlerCall->socket : nullptr;
}

bool IpcServer::isRequesterConnected(const QObject *requester) const
{
    const auto *socket = qobject_cast<const QLocalSocket *>(requester);
    if (socket == nullptr || !m_replyOrder.contains(const_cast<QLocalSocket *>(socket))
        || socket->state() != QLocalSocket::ConnectedState) {
        return false;
    }
#ifdef Q_OS_UNIX
    const qintptr descriptor = socket->socketDescriptor();
    if (descriptor < 0) {
        return false;
    }
    pollfd pfd{};
    pfd.fd = static_cast<int>(descriptor);
    pfd.events = 0;
    if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
        return false;
    }
#endif
    return true;
}

void IpcServer::answer(QLocalSocket *socket, quint64 request, const QByteArray &reply)
{
    const auto order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end() || request < order->nextReply || order->ready.contains(request)) {
        return;
    }
    order->disconnectHandlers.remove(request);
    order->ready.insert(request, reply);
    bool wrote = false;
    while (order->ready.contains(order->nextReply)) {
        socket->write(order->ready.take(order->nextReply));
        ++order->nextReply;
        wrote = true;
    }
    if (wrote) {
        socket->flush();
    }
}

bool IpcServer::listen(QString path, QString lockPath)
{
    if (lockPath.isEmpty()) lockPath = path + QStringLiteral(".lock");
    auto lock = std::make_unique<QLockFile>(lockPath);
    // Keep QLockFile's default stale lock time so dead-PID locks on this host
    // recover immediately, live owners are refused, and aged incomplete
    // lockfiles (for example a 0-byte file left by a crash before PID write)
    // still recover.
    if (!lock->tryLock(0)) {
        m_lastError = QStringLiteral("another muzaiten instance already owns %1").arg(lockPath);
        return false;
    }

    // A leftover socket file from an unclean shutdown would make listen() fail
    // forever. Only unlink it after taking the per-state lock; removeServer()
    // can unlink a live Unix socket, so it must not race another starter.
    QLocalServer::removeServer(path);
    if (!m_server->listen(path)) {
        m_lastError = m_server->errorString();
        lock->unlock();
        return false;
    }
    m_lock = std::move(lock);
    m_path = path;
    return true;
}

QString IpcServer::serverPath() const
{
    return m_path;
}

QString IpcServer::lastError() const
{
    return m_lastError;
}

void IpcServer::onNewConnection()
{
    while (QLocalSocket *socket = m_server->nextPendingConnection()) {
        socket->setReadBufferSize(maxRequestBytes + 1);
        m_buffers.insert(socket, {});
        m_replyOrder.insert(socket, {});
        connect(socket, &QLocalSocket::readyRead, this, [this, socket]() { onReadyRead(socket); });
        connect(socket, &QLocalSocket::disconnected, this, [this, socket]() {
            m_buffers.remove(socket);
            const ReplyOrder dropped = m_replyOrder.take(socket);
            socket->deleteLater();
            for (const DisconnectHandler &onDisconnect : dropped.disconnectHandlers) {
                if (onDisconnect) {
                    onDisconnect();
                }
            }
        });
    }
}

void IpcServer::onReadyRead(QLocalSocket *socket)
{
    if (!m_buffers.contains(socket)) {
        return;
    }
    m_buffers[socket] += socket->readAll();
    // A handler may pump the event loop (e.g. "raise" builds the window), during
    // which the client can disconnect — the disconnected slot then removes this
    // socket from m_buffers and deleteLater()s it. So never hold a reference into
    // m_buffers across a handler call, and re-validate the socket after each one.
    QPointer<QLocalSocket> guard(socket);
    qsizetype newline = -1;
    while (m_buffers.contains(socket) && (newline = m_buffers[socket].indexOf('\n')) >= 0) {
        if (newline > maxRequestBytes) {
            socket->write(encodeReply(errorPayload(QStringLiteral("request too large"))));
            m_buffers.remove(socket);
            socket->disconnectFromServer();
            return;
        }
        const QByteArray line = m_buffers[socket].left(newline).trimmed();
        m_buffers[socket].remove(0, newline + 1);
        if (line.isEmpty()) {
            continue;
        }
        HandlerCall call{socket, m_replyOrder[socket].nextRequest++};
        HandlerCall *const outerCall = std::exchange(m_handlerCall, &call);
        const QByteArray reply = replyFor(line);
        m_handlerCall = outerCall;
        if (guard.isNull()) {
            return;  // the client went away while the handler ran
        }
        if (!call.deferred) {
            answer(socket, call.request, reply);
        }
    }
    if (!guard.isNull() && m_buffers.contains(socket) && m_buffers[socket].size() > maxRequestBytes) {
        socket->write(encodeReply(errorPayload(QStringLiteral("request too large"))));
        socket->disconnectFromServer();
    }
}

QByteArray IpcServer::replyFor(const QByteArray &line)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return encodeReply(errorPayload(QStringLiteral("invalid request: expected a JSON object per line")));
    }
    const QJsonObject request = doc.object();
    const QString command = request.value(QStringLiteral("command")).toString();
    if (command.isEmpty()) {
        return encodeReply(errorPayload(QStringLiteral("missing \"command\"")));
    }
    if (!m_handler) {
        return encodeReply(errorPayload(QStringLiteral("server not ready")));
    }
    return encodeReply(m_handler(command, request.value(QStringLiteral("args")).toObject()));
}
