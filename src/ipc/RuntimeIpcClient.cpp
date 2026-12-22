#include "ipc/RuntimeIpcClient.h"

#include "ipc/IpcSocket.h"
#include "native/Sockets.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaObject>
#include <QPointer>
#include <QSocketNotifier>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <sys/socket.h>
#include <unistd.h>

RuntimeIpcClient::RuntimeIpcClient(QObject *parent)
    : RuntimeIpcClient(Options{}, parent)
{
}

RuntimeIpcClient::RuntimeIpcClient(Options options, QObject *parent)
    : QObject(parent)
    , m_options(std::move(options))
{
    ensurePersistentIdentity();
}

RuntimeIpcClient::~RuntimeIpcClient()
{
    ++m_connectionEpoch;
    closeNativeSocket();
    m_inFlight.clear();
    m_queued.clear();
    m_readBuffer.clear();
    m_writeBuffer.clear();
    m_writeOffset = 0;
}

void RuntimeIpcClient::closeNativeSocket() noexcept
{
    m_connecting = false;
    m_connected = false;
    if (m_readNotifier != nullptr) {
        m_readNotifier->setEnabled(false);
        delete m_readNotifier;
        m_readNotifier = nullptr;
    }
    if (m_writeNotifier != nullptr) {
        m_writeNotifier->setEnabled(false);
        delete m_writeNotifier;
        m_writeNotifier = nullptr;
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

void RuntimeIpcClient::ensurePersistentIdentity()
{
    m_options.clientId = m_options.clientId.trimmed();
    m_options.actorId = m_options.actorId.trimmed();
    if (m_options.clientId.isEmpty()) {
        m_options.clientId = QStringLiteral("ipc-%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    }
    if (m_options.actorId.isEmpty()) {
        m_options.actorId = m_options.clientId;
    }
    m_options.maxInboundLineBytes = std::max<qsizetype>(64 * 1024, m_options.maxInboundLineBytes);
}

void RuntimeIpcClient::setOptions(Options options)
{
    const QString prevClientId = m_options.clientId;
    const QString prevActorId = m_options.actorId;
    m_options = std::move(options);
    if (m_options.clientId.trimmed().isEmpty()) {
        m_options.clientId = prevClientId;
    }
    if (m_options.actorId.trimmed().isEmpty()) {
        m_options.actorId = m_options.clientId == prevClientId ? prevActorId : m_options.clientId;
    }
    ensurePersistentIdentity();
}

void RuntimeIpcClient::setClientIdentity(const QString &clientId, const QString &actorId)
{
    m_options.clientId = clientId.trimmed();
    m_options.actorId = actorId.trimmed();
    ensurePersistentIdentity();
}

void RuntimeIpcClient::setAccessTier(std::optional<muzaiten::AccessTier> tier, std::optional<bool> interactive)
{
    m_options.accessTier = tier;
    m_options.interactive = interactive;
}

void RuntimeIpcClient::setStoreGeneration(const QString &storeGeneration, bool requireGeneration)
{
    m_options.storeGeneration = storeGeneration.trimmed();
    m_options.requireGeneration = requireGeneration;
}

void RuntimeIpcClient::setSubscribeDomains(const QStringList &domains)
{
    m_options.subscribeDomains = domains;
}

void RuntimeIpcClient::setAutoAckEvents(bool enabled)
{
    m_options.autoAckEvents = enabled;
}

void RuntimeIpcClient::setAutoRebaseOnRequired(bool enabled)
{
    m_options.autoRebaseOnRequired = enabled;
}

void RuntimeIpcClient::setRebaseSlice(int offset, int limit, bool aroundCurrent)
{
    m_options.rebaseSliceOffset = std::max(0, offset);
    m_options.rebaseSliceLimit = std::clamp(limit, 0, 1000);
    m_options.rebaseSliceAroundCurrent = aroundCurrent;
}

bool RuntimeIpcClient::isConnected() const
{
    return m_fd >= 0 && m_connected;
}

QString RuntimeIpcClient::clientId() const
{
    return !m_negotiatedClientId.isEmpty() ? m_negotiatedClientId : m_options.clientId;
}

QString RuntimeIpcClient::actorId() const
{
    return !m_negotiatedActorId.isEmpty() ? m_negotiatedActorId : m_options.actorId;
}

void RuntimeIpcClient::setState(State next)
{
    if (m_state == next) {
        return;
    }
    m_state = next;
    emit stateChanged(m_state);
}

QJsonObject RuntimeIpcClient::errorReply(const QString &code, const QString &message)
{
    return {
        {QStringLiteral("ok"), false},
        {QStringLiteral("code"), code},
        {QStringLiteral("error"), message},
    };
}

QJsonObject RuntimeIpcClient::buildSliceArgs(int offset, int limit, bool aroundCurrent)
{
    QJsonObject args{
        {QStringLiteral("limit"), std::clamp(limit, 0, 1000)},
    };
    if (aroundCurrent) {
        args.insert(QStringLiteral("around_current"), true);
    } else {
        args.insert(QStringLiteral("offset"), std::max(0, offset));
    }
    return args;
}

void RuntimeIpcClient::failCommands(QQueue<PendingCommand> &queue, const QString &code, const QString &message)
{
    if (queue.isEmpty()) {
        return;
    }
    QQueue<PendingCommand> drained;
    drained.swap(queue);
    const QJsonObject reply = errorReply(code, message);
    QPointer<RuntimeIpcClient> guard(this);
    while (!drained.isEmpty()) {
        PendingCommand pending = drained.dequeue();
        if (pending.callback) {
            pending.callback(reply);
            if (guard.isNull()) {
                return;
            }
        }
    }
}

void RuntimeIpcClient::teardownSocket(const QString &failCode, const QString &failMessage, bool emitDisconnectedSignal)
{
    const bool wasActive = m_state != State::Disconnected || m_fd >= 0;
    ++m_connectionEpoch;

    closeNativeSocket();

    m_readBuffer.clear();
    m_writeBuffer.clear();
    m_writeOffset = 0;
    m_subscribed = false;
    m_rebaseInFlight = false;
    m_rebasePendingAgain = false;

    QQueue<PendingCommand> inFlight;
    inFlight.swap(m_inFlight);
    QQueue<PendingCommand> queued;
    queued.swap(m_queued);

    setState(State::Disconnected);

    QPointer<RuntimeIpcClient> guard(this);
    failCommands(inFlight, failCode, failMessage);
    if (guard.isNull()) {
        return;
    }
    failCommands(queued, failCode, failMessage);
    if (guard.isNull()) {
        return;
    }
    if (emitDisconnectedSignal && wasActive) {
        emit disconnected();
    }
}

void RuntimeIpcClient::connectToRuntime(const QString &stateDir)
{
    connectToSocket(IpcSocket::serverPath(stateDir));
}

void RuntimeIpcClient::attachConnectedNotifiers(quint64 epoch)
{
    if (m_readNotifier == nullptr) {
        m_readNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
        connect(m_readNotifier, &QSocketNotifier::activated, this, [this, epoch]() {
            onSocketReadyRead(epoch);
        });
    }
    if (m_writeNotifier == nullptr) {
        m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        connect(m_writeNotifier, &QSocketNotifier::activated, this, [this, epoch]() {
            onSocketWriteReady(epoch);
        });
    }
    m_writeNotifier->setEnabled(m_writeOffset < m_writeBuffer.size());
}

void RuntimeIpcClient::connectToSocket(const QString &socketPath)
{
    ensurePersistentIdentity();
    const QString trimmedPath = socketPath.trimmed();
    if (m_fd >= 0 || m_state != State::Disconnected) {
        teardownSocket(QStringLiteral("reconnecting"),
                       QStringLiteral("IPC connection replaced by a new connection attempt"),
                       /*emitDisconnectedSignal=*/false);
    }

    m_socketPath = trimmedPath;
    QString socketError;
    if (!IpcSocket::validateSocketPath(m_socketPath, &socketError)) {
        emit transportError(socketError);
        return;
    }

    const quint64 epoch = ++m_connectionEpoch;
    setState(State::Connecting);

    const QByteArray encoded = QFile::encodeName(m_socketPath);
    auto res = muzaiten::native::connectUnixNonBlocking(
        std::string_view(encoded.constData(), static_cast<size_t>(encoded.size())));
    if (res.fd < 0) {
        const QString errText = !res.errorString.empty()
            ? QString::fromStdString(res.errorString)
            : QStringLiteral("IPC socket error");
        onSocketError(epoch, /*isPeerClosed=*/false, errText);
        return;
    }

    m_fd = res.fd;
    if (res.inProgress) {
        m_connecting = true;
        m_connected = false;
        m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        connect(m_writeNotifier, &QSocketNotifier::activated, this, [this, epoch]() {
            onSocketWriteReady(epoch);
        });
        return;
    }

    m_connecting = false;
    m_connected = true;
    attachConnectedNotifiers(epoch);
    onSocketConnected(epoch);
}

bool RuntimeIpcClient::reconnect()
{
    if (m_socketPath.isEmpty()) {
        return false;
    }
    const QString target = m_socketPath;
    connectToSocket(target);
    return true;
}

void RuntimeIpcClient::disconnectFromRuntime()
{
    teardownSocket(QStringLiteral("disconnected"),
                   QStringLiteral("Disconnected from muzaiten runtime"),
                   /*emitDisconnectedSignal=*/true);
}

bool RuntimeIpcClient::flushWriteBuffer()
{
    if (!isConnected()) {
        return false;
    }
    while (m_writeOffset < m_writeBuffer.size()) {
        const qsizetype remaining = m_writeBuffer.size() - m_writeOffset;
        const ssize_t n = ::send(m_fd, m_writeBuffer.constData() + m_writeOffset,
                                 static_cast<size_t>(remaining), MSG_NOSIGNAL);
        if (n > 0) {
            m_writeOffset += static_cast<qsizetype>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        return false;
    }
    if (m_writeOffset >= m_writeBuffer.size()) {
        m_writeBuffer.clear();
        m_writeOffset = 0;
        if (m_writeNotifier != nullptr) {
            m_writeNotifier->setEnabled(false);
        }
    } else {
        if (m_writeOffset >= 64 * 1024) {
            m_writeBuffer.remove(0, m_writeOffset);
            m_writeOffset = 0;
        }
        if (m_writeNotifier != nullptr) {
            m_writeNotifier->setEnabled(true);
        }
    }
    return true;
}

bool RuntimeIpcClient::writeCommandImmediate(const QString &command, const QJsonObject &args,
                                             ReplyCallback callback, bool internal)
{
    if (!isConnected()) {
        if (callback) {
            QMetaObject::invokeMethod(this, [cb = std::move(callback)]() {
                cb(errorReply(QStringLiteral("not-connected"),
                              QStringLiteral("Not connected to muzaiten runtime")));
            }, Qt::QueuedConnection);
        }
        return false;
    }

    QJsonObject envelope{
        {QStringLiteral("command"), command},
        {QStringLiteral("args"), args},
    };
    if (!m_options.storeGeneration.isEmpty() && !args.contains(QStringLiteral("store_generation"))) {
        envelope.insert(QStringLiteral("store_generation"), m_options.storeGeneration);
    }

    const QByteArray frame = QJsonDocument(envelope).toJson(QJsonDocument::Compact) + '\n';
    m_inFlight.enqueue(PendingCommand{command, args, std::move(callback), internal});
    const qsizetype priorSize = m_writeBuffer.size();
    m_writeBuffer.append(frame);
    if (!flushWriteBuffer()) {
        const int err = errno;
        m_writeBuffer.truncate(priorSize);
        PendingCommand failed = m_inFlight.takeLast();
        const QString errText = QString::fromLocal8Bit(std::strerror(err));
        if (failed.callback) {
            QMetaObject::invokeMethod(this, [cb = std::move(failed.callback), errText]() {
                cb(errorReply(QStringLiteral("write-failed"), errText));
            }, Qt::QueuedConnection);
        }
        return false;
    }
    return true;
}

void RuntimeIpcClient::flushQueuedCommands()
{
    while (m_state == State::Ready && !m_queued.isEmpty()) {
        PendingCommand next = m_queued.dequeue();
        writeCommandImmediate(next.command, next.args, std::move(next.callback), next.internal);
    }
}

bool RuntimeIpcClient::sendCommand(const QString &command, const QJsonObject &args, ReplyCallback callback)
{
    if (command.trimmed().isEmpty()) {
        if (callback) {
            QMetaObject::invokeMethod(this, [cb = std::move(callback)]() {
                cb(errorReply(QStringLiteral("invalid-request"),
                              QStringLiteral("IPC command name must not be empty")));
            }, Qt::QueuedConnection);
        }
        return false;
    }

    if (m_state == State::Disconnected) {
        if (callback) {
            QMetaObject::invokeMethod(this, [cb = std::move(callback)]() {
                cb(errorReply(QStringLiteral("not-connected"),
                              QStringLiteral("Not connected to muzaiten runtime")));
            }, Qt::QueuedConnection);
        }
        return false;
    }

    if (m_state == State::Ready) {
        return writeCommandImmediate(command, args, std::move(callback), /*internal=*/false);
    }

    m_queued.enqueue(PendingCommand{command, args, std::move(callback), /*internal=*/false});
    return true;
}

bool RuntimeIpcClient::subscribe(const QStringList &domains, std::optional<quint64> sinceRevision,
                                 ReplyCallback callback)
{
    QStringList effectiveDomains = domains.isEmpty() ? m_options.subscribeDomains : domains;
    QJsonObject args{
        {QStringLiteral("domains"), QJsonArray::fromStringList(effectiveDomains)},
    };
    if (sinceRevision.has_value()) {
        args.insert(QStringLiteral("since_revision"), static_cast<qint64>(*sinceRevision));
    }
    const quint64 epoch = m_connectionEpoch;
    return sendCommand(QStringLiteral("subscribe"), args,
                       [this, epoch, cb = std::move(callback)](const QJsonObject &reply) {
                           if (epoch == m_connectionEpoch && reply.value(QStringLiteral("ok")).toBool()) {
                               m_subscribed = reply.value(QStringLiteral("subscribed")).toBool(true);
                           }
                           if (cb) {
                               cb(reply);
                           }
                       });
}

bool RuntimeIpcClient::requestRuntimeInfo(ReplyCallback callback)
{
    return sendCommand(QStringLiteral("runtime-info"), {}, std::move(callback));
}

bool RuntimeIpcClient::requestStatus(ReplyCallback callback)
{
    return sendCommand(QStringLiteral("status"), {}, std::move(callback));
}

bool RuntimeIpcClient::requestDiagnostics(ReplyCallback callback)
{
    return sendCommand(QStringLiteral("ipc-diagnostics"), {}, std::move(callback));
}

bool RuntimeIpcClient::requestQueueSlice(int offset, int limit, bool aroundCurrent, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("queue"), buildSliceArgs(offset, limit, aroundCurrent), std::move(callback));
}

bool RuntimeIpcClient::requestSyncSlice(int offset, int limit, bool aroundCurrent, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("sync"), buildSliceArgs(offset, limit, aroundCurrent), std::move(callback));
}

bool RuntimeIpcClient::setRepeatMode(const QString &mode, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("repeat"),
                       {{QStringLiteral("mode"), mode.trimmed().toLower()}},
                       std::move(callback));
}

bool RuntimeIpcClient::setShuffleMode(const QString &mode, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("shuffle"),
                       {{QStringLiteral("mode"), mode.trimmed().toLower()}},
                       std::move(callback));
}

bool RuntimeIpcClient::acknowledgeRevision(quint64 revision, ReplyCallback callback)
{
    const quint64 epoch = m_connectionEpoch;
    const QJsonObject args{
        {QStringLiteral("revision"), static_cast<qint64>(revision)},
    };
    return sendCommand(QStringLiteral("ack"), args,
                       [this, epoch, revision, cb = std::move(callback)](const QJsonObject &reply) {
                           QPointer<RuntimeIpcClient> guard(this);
                           if (epoch == m_connectionEpoch && reply.value(QStringLiteral("ok")).toBool()) {
                               const qint64 acked = reply.value(QStringLiteral("acknowledged_revision"))
                                   .toInteger(static_cast<qint64>(revision));
                               if (acked >= 0) {
                                   m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision,
                                                                         static_cast<quint64>(acked));
                               }
                               if (reply.value(QStringLiteral("rebase_required")).toBool(false)) {
                                   const quint64 currentRev = static_cast<quint64>(std::max<qint64>(
                                       0, reply.value(QStringLiteral("current_revision")).toInteger(0)));
                                   const quint64 dropped = static_cast<quint64>(std::max<qint64>(
                                       0, reply.value(QStringLiteral("dropped_deltas")).toInteger(0)));
                                   triggerRebaseRecovery(epoch, m_lastAcknowledgedRevision, currentRev, dropped);
                               }
                           }
                           if (!guard.isNull() && cb) {
                               cb(reply);
                           }
                       });
}

bool RuntimeIpcClient::requestRuntimeShutdown(bool wait, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("runtime-shutdown"),
                       {{QStringLiteral("wait"), wait}},
                       std::move(callback));
}

void RuntimeIpcClient::onSocketConnected(quint64 epoch)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    setState(State::Handshaking);
    beginHandshake();
}

void RuntimeIpcClient::onSocketWriteReady(quint64 epoch)
{
    if (epoch != m_connectionEpoch || m_fd < 0) {
        return;
    }
    if (m_connecting) {
        auto [soErr, soMsg] = muzaiten::native::finishNonBlockingConnect(m_fd);
        m_connecting = false;
        if (soErr != muzaiten::native::SocketError::None) {
            const QString errText = !soMsg.empty()
                ? QString::fromStdString(soMsg)
                : QStringLiteral("IPC socket connect error");
            onSocketError(epoch, /*isPeerClosed=*/false, errText);
            return;
        }
        m_connected = true;
        attachConnectedNotifiers(epoch);
        onSocketConnected(epoch);
        return;
    }

    if (!flushWriteBuffer()) {
        const int err = errno;
        if (err == EPIPE || err == ECONNRESET) {
            onSocketDisconnected(epoch);
        } else {
            onSocketError(epoch, /*isPeerClosed=*/false, QString::fromLocal8Bit(std::strerror(err)));
        }
    }
}

void RuntimeIpcClient::beginHandshake()
{
    ensurePersistentIdentity();
    QJsonObject args{
        {QStringLiteral("client_id"), m_options.clientId},
        {QStringLiteral("actor_id"), m_options.actorId},
    };
    if (m_options.accessTier.has_value()) {
        args.insert(QStringLiteral("access_tier"), muzaiten::accessTierName(*m_options.accessTier));
        if (m_options.interactive.has_value()) {
            args.insert(QStringLiteral("interactive"), *m_options.interactive);
        }
    }
    if (m_options.requireGeneration) {
        args.insert(QStringLiteral("require_generation"), true);
    }

    const quint64 epoch = m_connectionEpoch;
    writeCommandImmediate(QStringLiteral("hello"), args, [this, epoch](const QJsonObject &reply) {
        if (epoch != m_connectionEpoch) {
            return;
        }
        if (!reply.value(QStringLiteral("ok")).toBool()) {
            const QString code = reply.value(QStringLiteral("code")).toString(QStringLiteral("handshake-failed"));
            const QString err = reply.value(QStringLiteral("error")).toString(QStringLiteral("IPC hello failed"));
            QPointer<RuntimeIpcClient> guard(this);
            teardownSocket(code, err, /*emitDisconnectedSignal=*/false);
            if (!guard.isNull()) {
                emit handshakeFailed(code, err);
                emit disconnected();
            }
            return;
        }
        const QString cid = reply.value(QStringLiteral("client_id")).toString();
        const QString aid = reply.value(QStringLiteral("actor_id")).toString();
        if (!cid.isEmpty()) {
            m_negotiatedClientId = cid;
        }
        if (!aid.isEmpty()) {
            m_negotiatedActorId = aid;
        }
        if (m_options.autoSubscribe) {
            beginAutoSubscribe();
        } else {
            finishReadyTransition();
        }
    }, /*internal=*/true);
}

void RuntimeIpcClient::beginAutoSubscribe()
{
    QJsonObject args{
        {QStringLiteral("domains"), QJsonArray::fromStringList(m_options.subscribeDomains)},
    };
    if (m_options.sinceRevision.has_value()) {
        args.insert(QStringLiteral("since_revision"), static_cast<qint64>(*m_options.sinceRevision));
    } else if (m_lastSeenRevision > 0) {
        args.insert(QStringLiteral("since_revision"), static_cast<qint64>(m_lastSeenRevision));
    }

    const quint64 epoch = m_connectionEpoch;
    writeCommandImmediate(QStringLiteral("subscribe"), args, [this, epoch](const QJsonObject &reply) {
        if (epoch != m_connectionEpoch) {
            return;
        }
        if (!reply.value(QStringLiteral("ok")).toBool()) {
            const QString code = reply.value(QStringLiteral("code")).toString(QStringLiteral("subscribe-failed"));
            const QString err = reply.value(QStringLiteral("error")).toString(QStringLiteral("IPC subscribe failed"));
            QPointer<RuntimeIpcClient> guard(this);
            teardownSocket(code, err, /*emitDisconnectedSignal=*/false);
            if (!guard.isNull()) {
                emit handshakeFailed(code, err);
                emit disconnected();
            }
            return;
        }
        m_subscribed = reply.value(QStringLiteral("subscribed")).toBool(true);
        const qint64 acked = reply.value(QStringLiteral("acknowledged_revision")).toInteger(-1);
        if (acked >= 0) {
            m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision, static_cast<quint64>(acked));
        }
        finishReadyTransition();
    }, /*internal=*/true);
}

void RuntimeIpcClient::finishReadyTransition()
{
    QPointer<RuntimeIpcClient> guard(this);
    setState(State::Ready);
    if (guard.isNull() || m_state != State::Ready) {
        return;
    }
    flushQueuedCommands();
    if (guard.isNull() || m_state != State::Ready) {
        return;
    }
    emit ready();
}

void RuntimeIpcClient::onSocketReadyRead(quint64 epoch)
{
    if (epoch != m_connectionEpoch || m_fd < 0) {
        return;
    }

    bool peerClosed = false;
    int readErr = 0;
    char chunk[16384];
    for (;;) {
        const ssize_t n = ::recv(m_fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            m_readBuffer.append(chunk, static_cast<qsizetype>(n));
            continue;
        }
        if (n == 0) {
            peerClosed = true;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        readErr = errno;
        break;
    }

    QPointer<RuntimeIpcClient> guard(this);
    qsizetype newline = -1;
    while (!guard.isNull() && epoch == m_connectionEpoch
           && (newline = m_readBuffer.indexOf('\n')) >= 0) {
        if (newline > m_options.maxInboundLineBytes) {
            const QString msg = QStringLiteral("IPC message exceeded maximum inbound line size");
            teardownSocket(QStringLiteral("protocol-error"), msg, /*emitDisconnectedSignal=*/false);
            if (!guard.isNull()) {
                emit protocolError(msg);
                emit disconnected();
            }
            return;
        }
        const QByteArray line = m_readBuffer.left(newline).trimmed();
        m_readBuffer.remove(0, newline + 1);
        if (line.isEmpty()) {
            continue;
        }

        QJsonParseError parseError{};
        const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
        if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
            emit protocolError(QStringLiteral("Malformed JSON message from muzaiten runtime: %1")
                                   .arg(parseError.errorString()));
            continue;
        }
        handleMessage(epoch, doc.object());
    }

    if (!guard.isNull() && epoch == m_connectionEpoch && m_readBuffer.size() > m_options.maxInboundLineBytes) {
        const QString msg = QStringLiteral("IPC stream exceeded maximum inbound buffer size");
        teardownSocket(QStringLiteral("protocol-error"), msg, /*emitDisconnectedSignal=*/false);
        if (!guard.isNull()) {
            emit protocolError(msg);
            emit disconnected();
        }
        return;
    }

    if (!guard.isNull() && epoch == m_connectionEpoch) {
        if (peerClosed) {
            onSocketDisconnected(epoch);
        } else if (readErr != 0) {
            const bool isPeerClosed = (readErr == ECONNRESET || readErr == EPIPE);
            if (isPeerClosed) {
                onSocketDisconnected(epoch);
            } else {
                onSocketError(epoch, /*isPeerClosed=*/false, QString::fromLocal8Bit(std::strerror(readErr)));
            }
        }
    }
}

void RuntimeIpcClient::onSocketDisconnected(quint64 epoch)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    teardownSocket(QStringLiteral("disconnected"),
                   QStringLiteral("IPC server closed the connection"),
                   /*emitDisconnectedSignal=*/true);
}

void RuntimeIpcClient::onSocketError(quint64 epoch, bool isPeerClosed, const QString &errorString)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    if (isPeerClosed) {
        return;
    }
    QPointer<RuntimeIpcClient> guard(this);
    emit transportError(errorString);
    if (guard.isNull() || epoch != m_connectionEpoch) {
        return;
    }
    if (!isConnected()) {
        teardownSocket(QStringLiteral("transport-error"), errorString, /*emitDisconnectedSignal=*/true);
    }
}

void RuntimeIpcClient::updateMetadataFromPayload(const QJsonObject &payload)
{
    if (payload.contains(QStringLiteral("incarnation"))) {
        const qint64 inc = payload.value(QStringLiteral("incarnation")).toInteger(0);
        if (inc > 0) {
            m_incarnation = static_cast<quint64>(inc);
        }
    }
    if (payload.contains(QStringLiteral("generation"))) {
        const QString gen = payload.value(QStringLiteral("generation")).toString();
        if (!gen.isEmpty()) {
            m_negotiatedGeneration = gen;
        }
    }
    if (payload.contains(QStringLiteral("effect_watermark"))) {
        const qint64 rev = payload.value(QStringLiteral("effect_watermark")).toInteger(-1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<quint64>(rev));
        }
    }
    if (payload.contains(QStringLiteral("current_revision"))) {
        const qint64 rev = payload.value(QStringLiteral("current_revision")).toInteger(-1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<quint64>(rev));
        }
    }
    if (!payload.contains(QStringLiteral("queue_revision")) && payload.contains(QStringLiteral("revision"))) {
        const qint64 rev = payload.value(QStringLiteral("revision")).toInteger(-1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<quint64>(rev));
        }
    }
}

void RuntimeIpcClient::handleMessage(quint64 epoch, const QJsonObject &message)
{
    updateMetadataFromPayload(message);
    if (message.contains(QStringLiteral("ok"))) {
        handleReply(epoch, message);
    } else {
        handleEvent(epoch, message);
    }
}

void RuntimeIpcClient::handleReply(quint64 epoch, const QJsonObject &reply)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    if (m_inFlight.isEmpty()) {
        emit protocolError(QStringLiteral("Received unexpected IPC reply with no pending command"));
        return;
    }
    PendingCommand pending = m_inFlight.dequeue();
    if (pending.callback) {
        pending.callback(reply);
    }
}

void RuntimeIpcClient::handleEvent(quint64 epoch, const QJsonObject &event)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    QPointer<RuntimeIpcClient> guard(this);
    const QString type = event.value(QStringLiteral("type")).toString();
    emit eventReceived(event);
    if (guard.isNull() || epoch != m_connectionEpoch) {
        return;
    }

    if (type == QLatin1String("rebase-required") || type == QLatin1String("rebase_required")) {
        const quint64 acked = static_cast<quint64>(std::max<qint64>(
            0, event.value(QStringLiteral("acknowledged_revision")).toInteger(0)));
        const quint64 current = static_cast<quint64>(std::max<qint64>(
            0, event.value(QStringLiteral("current_revision")).toInteger(0)));
        const quint64 dropped = static_cast<quint64>(std::max<qint64>(
            0, event.value(QStringLiteral("dropped_deltas")).toInteger(0)));
        triggerRebaseRecovery(epoch, acked, current, dropped);
        return;
    }

    if (m_options.autoAckEvents && m_state == State::Ready && !m_rebaseInFlight) {
        const qint64 rev = event.value(QStringLiteral("revision")).toInteger(-1);
        if (rev > 0 && static_cast<quint64>(rev) > m_lastAcknowledgedRevision) {
            acknowledgeRevision(static_cast<quint64>(rev));
        }
    }
}

void RuntimeIpcClient::triggerRebaseRecovery(quint64 epoch, quint64 acknowledgedRevision,
                                             quint64 currentRevision, quint64 droppedDeltas)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    QPointer<RuntimeIpcClient> guard(this);
    emit rebaseRequired(acknowledgedRevision, currentRevision, droppedDeltas);
    if (guard.isNull() || epoch != m_connectionEpoch || !m_options.autoRebaseOnRequired || m_state != State::Ready) {
        return;
    }
    if (m_rebaseInFlight) {
        m_rebasePendingAgain = true;
        return;
    }
    startRebaseSync(epoch);
}

void RuntimeIpcClient::startRebaseSync(quint64 epoch)
{
    m_rebaseInFlight = true;
    m_rebasePendingAgain = false;
    requestSyncSlice(m_options.rebaseSliceOffset,
                     m_options.rebaseSliceLimit,
                     m_options.rebaseSliceAroundCurrent,
                     [this, epoch](const QJsonObject &reply) {
                         if (epoch != m_connectionEpoch) {
                             return;
                         }
                         QPointer<RuntimeIpcClient> guard(this);
                         m_rebaseInFlight = false;
                         if (reply.value(QStringLiteral("ok")).toBool()) {
                             const qint64 wm = reply.value(QStringLiteral("effect_watermark")).toInteger(-1);
                             if (wm >= 0) {
                                 m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision,
                                                                       static_cast<quint64>(wm));
                             }
                             emit rebased(reply);
                         } else {
                             emit rebaseFailed(
                                 reply.value(QStringLiteral("code")).toString(QStringLiteral("rebase-failed")),
                                 reply.value(QStringLiteral("error")).toString(QStringLiteral("Sliced sync rebase failed")));
                         }
                         if (!guard.isNull() && epoch == m_connectionEpoch
                             && m_rebasePendingAgain && m_options.autoRebaseOnRequired && m_state == State::Ready) {
                             startRebaseSync(epoch);
                         }
                     });
}
