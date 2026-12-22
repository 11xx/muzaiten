#include "ipc/RuntimeIpcClient.h"

#include "core/JsonQt.h"
#include "native/EventLoop.h"
#include "ipc/IpcSocket.h"
#include "native/Crypto.h"
#include "native/Sockets.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

RuntimeIpcClient::RuntimeIpcClient(muzaiten::native::EventLoop *loop)
    : RuntimeIpcClient(Options{}, loop)
{
}

RuntimeIpcClient::RuntimeIpcClient(Options options, muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_options(std::move(options))
{
    ensurePersistentIdentity();
}

RuntimeIpcClient::~RuntimeIpcClient()
{
    m_alive.invalidate();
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
    m_watchWrite = false;
    if (m_fdWatched && m_fd >= 0 && m_loop != nullptr) {
        m_loop->removeFd(m_fd);
        m_fdWatched = false;
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

void RuntimeIpcClient::updateSocketWatch() noexcept
{
    if (!m_fdWatched || m_fd < 0 || m_loop == nullptr) {
        return;
    }
    uint32_t events = 0;
    if (m_connecting) {
        events = EPOLLOUT;
    } else if (m_connected) {
        events = EPOLLIN | (m_watchWrite ? static_cast<uint32_t>(EPOLLOUT) : 0u);
    }
    if (events != 0u) {
        m_loop->updateFd(m_fd, events);
    }
}

void RuntimeIpcClient::ensurePersistentIdentity()
{
    m_options.clientId = m_options.clientId.trimmed();
    m_options.actorId = m_options.actorId.trimmed();
    if (m_options.clientId.isEmpty()) {
        m_options.clientId = QStringLiteral("ipc-%1")
            .arg(QString::fromStdString(muzaiten::native::randomUuidV4()));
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
    stateChanged(m_state);
}

muzaiten::native::Json RuntimeIpcClient::errorReply(const QString &code, const QString &message)
{
    return {
        {"ok", false},
        {"code", muzaiten::jsonqt::jstr(code)},
        {"error", muzaiten::jsonqt::jstr(message)},
    };
}

muzaiten::native::Json RuntimeIpcClient::buildSliceArgs(int offset, int limit, bool aroundCurrent)
{
    muzaiten::native::Json args{
        {"limit", std::clamp(limit, 0, 1000)},
    };
    if (aroundCurrent) {
        args["around_current"] = true;
    } else {
        args["offset"] = std::max(0, offset);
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
    const muzaiten::native::Json reply = errorReply(code, message);
    const auto guard = m_alive.token();
    while (!drained.isEmpty()) {
        PendingCommand pending = drained.dequeue();
        if (pending.callback) {
            pending.callback(reply);
            if (!guard) {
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

    const auto guard = m_alive.token();
    failCommands(inFlight, failCode, failMessage);
    if (!guard) {
        return;
    }
    failCommands(queued, failCode, failMessage);
    if (!guard) {
        return;
    }
    if (emitDisconnectedSignal && wasActive) {
        disconnected();
    }
}

void RuntimeIpcClient::connectToRuntime(const QString &stateDir)
{
    connectToSocket(IpcSocket::serverPath(stateDir));
}

void RuntimeIpcClient::attachConnectedNotifiers(quint64 epoch)
{
    m_watchWrite = m_writeOffset < m_writeBuffer.size();
    const uint32_t events = EPOLLIN | (m_watchWrite ? static_cast<uint32_t>(EPOLLOUT) : 0u);
    if (!m_fdWatched) {
        m_fdWatched = m_loop->addFd(m_fd, events, [this, alive = m_alive.token(), epoch](uint32_t revents) {
            if (!alive || epoch != m_connectionEpoch) {
                return;
            }
            if (m_connecting) {
                if ((revents & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0) {
                    onSocketWriteReady(epoch);
                }
                return;
            }
            if ((revents & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0) {
                onSocketReadyRead(epoch);
            }
            if (alive && epoch == m_connectionEpoch && m_connected && (revents & EPOLLOUT) != 0) {
                onSocketWriteReady(epoch);
            }
        });
    } else {
        m_loop->updateFd(m_fd, events);
    }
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
        transportError(socketError);
        return;
    }

    const quint64 epoch = ++m_connectionEpoch;
    setState(State::Connecting);

    const QByteArray encoded = m_socketPath.toUtf8();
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
        m_watchWrite = true;
        m_fdWatched = m_loop->addFd(m_fd, EPOLLOUT, [this, alive = m_alive.token(), epoch](uint32_t revents) {
            if (!alive || epoch != m_connectionEpoch) {
                return;
            }
            if (m_connecting) {
                if ((revents & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0) {
                    onSocketWriteReady(epoch);
                }
                return;
            }
            if ((revents & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0) {
                onSocketReadyRead(epoch);
            }
            if (alive && epoch == m_connectionEpoch && m_connected && (revents & EPOLLOUT) != 0) {
                onSocketWriteReady(epoch);
            }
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
        if (m_watchWrite) {
            m_watchWrite = false;
            updateSocketWatch();
        }
    } else {
        if (m_writeOffset >= 64 * 1024) {
            m_writeBuffer.remove(0, m_writeOffset);
            m_writeOffset = 0;
        }
        if (!m_watchWrite) {
            m_watchWrite = true;
            updateSocketWatch();
        }
    }
    return true;
}

bool RuntimeIpcClient::writeCommandImmediate(const QString &command, const muzaiten::native::Json &args,
                                             ReplyCallback callback, bool internal)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    if (!isConnected()) {
        if (callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(callback)]() {
                if (!alive) return;
                cb(errorReply(QStringLiteral("not-connected"),
                              QStringLiteral("Not connected to muzaiten runtime")));
            });
        }
        return false;
    }

    const Json safeArgs = args.is_object() ? args : Json::object();
    Json envelope{
        {"command", jsonqt::jstr(command)},
        {"args", safeArgs},
    };
    if (!m_options.storeGeneration.isEmpty() && !safeArgs.contains("store_generation")) {
        envelope["store_generation"] = jsonqt::jstr(m_options.storeGeneration);
    }

    const QByteArray frame = jsonqt::toJsonBytes(envelope) + '\n';
    m_inFlight.enqueue(PendingCommand{command, safeArgs, std::move(callback), internal});
    const qsizetype priorSize = m_writeBuffer.size();
    m_writeBuffer.append(frame);
    if (!flushWriteBuffer()) {
        const int err = errno;
        m_writeBuffer.truncate(priorSize);
        PendingCommand failed = m_inFlight.takeLast();
        const QString errText = QString::fromLocal8Bit(std::strerror(err));
        if (failed.callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(failed.callback), errText]() {
                if (!alive) return;
                cb(errorReply(QStringLiteral("write-failed"), errText));
            });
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

bool RuntimeIpcClient::sendCommand(const QString &command, const muzaiten::native::Json &args, ReplyCallback callback)
{
    if (command.trimmed().isEmpty()) {
        if (callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(callback)]() {
                if (!alive) return;
                cb(errorReply(QStringLiteral("invalid-request"),
                              QStringLiteral("IPC command name must not be empty")));
            });
        }
        return false;
    }

    if (m_state == State::Disconnected) {
        if (callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(callback)]() {
                if (!alive) return;
                cb(errorReply(QStringLiteral("not-connected"),
                              QStringLiteral("Not connected to muzaiten runtime")));
            });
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
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    QStringList effectiveDomains = domains.isEmpty() ? m_options.subscribeDomains : domains;
    Json args{
        {"domains", jsonqt::toJsonStringArray(effectiveDomains)},
    };
    if (sinceRevision.has_value()) {
        args["since_revision"] = static_cast<qint64>(*sinceRevision);
    }
    const quint64 epoch = m_connectionEpoch;
    return sendCommand(QStringLiteral("subscribe"), args,
                       [this, epoch, cb = std::move(callback)](const Json &reply) {
                           if (epoch == m_connectionEpoch && jsonqt::boolField(reply, "ok", false)) {
                               m_subscribed = jsonqt::boolField(reply, "subscribed", true);
                           }
                           if (cb) {
                               cb(reply);
                           }
                       });
}

bool RuntimeIpcClient::requestRuntimeInfo(ReplyCallback callback)
{
    return sendCommand(QStringLiteral("runtime-info"), muzaiten::native::Json::object(), std::move(callback));
}

bool RuntimeIpcClient::requestStatus(ReplyCallback callback)
{
    return sendCommand(QStringLiteral("status"), muzaiten::native::Json::object(), std::move(callback));
}

bool RuntimeIpcClient::requestDiagnostics(ReplyCallback callback)
{
    return sendCommand(QStringLiteral("ipc-diagnostics"), muzaiten::native::Json::object(), std::move(callback));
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
                       muzaiten::native::Json{{"mode", muzaiten::jsonqt::jstr(mode.trimmed().toLower())}},
                       std::move(callback));
}

bool RuntimeIpcClient::setShuffleMode(const QString &mode, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("shuffle"),
                       muzaiten::native::Json{{"mode", muzaiten::jsonqt::jstr(mode.trimmed().toLower())}},
                       std::move(callback));
}

bool RuntimeIpcClient::acknowledgeRevision(quint64 revision, ReplyCallback callback)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    const quint64 epoch = m_connectionEpoch;
    const Json args{
        {"revision", static_cast<qint64>(revision)},
    };
    return sendCommand(QStringLiteral("ack"), args,
                       [this, epoch, revision, cb = std::move(callback)](const Json &reply) {
                           const auto guard = m_alive.token();
                           if (epoch == m_connectionEpoch && jsonqt::boolField(reply, "ok", false)) {
                               const qint64 acked = jsonqt::int64Field(
                                   reply, "acknowledged_revision", static_cast<qint64>(revision));
                               if (acked >= 0) {
                                   m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision,
                                                                         static_cast<quint64>(acked));
                               }
                               if (jsonqt::boolField(reply, "rebase_required", false)) {
                                   const quint64 currentRev = static_cast<quint64>(std::max<qint64>(
                                       0, jsonqt::int64Field(reply, "current_revision", 0)));
                                   const quint64 dropped = static_cast<quint64>(std::max<qint64>(
                                       0, jsonqt::int64Field(reply, "dropped_deltas", 0)));
                                   triggerRebaseRecovery(epoch, m_lastAcknowledgedRevision, currentRev, dropped);
                               }
                           }
                           if (guard && cb) {
                               cb(reply);
                           }
                       });
}

bool RuntimeIpcClient::requestRuntimeShutdown(bool wait, ReplyCallback callback)
{
    return sendCommand(QStringLiteral("runtime-shutdown"),
                       muzaiten::native::Json{{"wait", wait}},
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
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    ensurePersistentIdentity();
    Json args{
        {"client_id", jsonqt::jstr(m_options.clientId)},
        {"actor_id", jsonqt::jstr(m_options.actorId)},
    };
    if (m_options.accessTier.has_value()) {
        args["access_tier"] = jsonqt::jstr(muzaiten::accessTierName(*m_options.accessTier));
        if (m_options.interactive.has_value()) {
            args["interactive"] = *m_options.interactive;
        }
    }
    if (m_options.requireGeneration) {
        args["require_generation"] = true;
    }

    const quint64 epoch = m_connectionEpoch;
    writeCommandImmediate(QStringLiteral("hello"), args, [this, epoch](const Json &reply) {
        if (epoch != m_connectionEpoch) {
            return;
        }
        if (!jsonqt::boolField(reply, "ok", false)) {
            const QString code = jsonqt::qstr(reply, "code", QStringLiteral("handshake-failed"));
            const QString err = jsonqt::qstr(reply, "error", QStringLiteral("IPC hello failed"));
            const auto guard = m_alive.token();
            teardownSocket(code, err, /*emitDisconnectedSignal=*/false);
            if (guard) {
                handshakeFailed(code, err);
                disconnected();
            }
            return;
        }
        const QString cid = jsonqt::qstr(reply, "client_id");
        const QString aid = jsonqt::qstr(reply, "actor_id");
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
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    Json args{
        {"domains", jsonqt::toJsonStringArray(m_options.subscribeDomains)},
    };
    if (m_options.sinceRevision.has_value()) {
        args["since_revision"] = static_cast<qint64>(*m_options.sinceRevision);
    } else if (m_lastSeenRevision > 0) {
        args["since_revision"] = static_cast<qint64>(m_lastSeenRevision);
    }

    const quint64 epoch = m_connectionEpoch;
    writeCommandImmediate(QStringLiteral("subscribe"), args, [this, epoch](const Json &reply) {
        if (epoch != m_connectionEpoch) {
            return;
        }
        if (!jsonqt::boolField(reply, "ok", false)) {
            const QString code = jsonqt::qstr(reply, "code", QStringLiteral("subscribe-failed"));
            const QString err = jsonqt::qstr(reply, "error", QStringLiteral("IPC subscribe failed"));
            const auto guard = m_alive.token();
            teardownSocket(code, err, /*emitDisconnectedSignal=*/false);
            if (guard) {
                handshakeFailed(code, err);
                disconnected();
            }
            return;
        }
        m_subscribed = jsonqt::boolField(reply, "subscribed", true);
        const qint64 acked = jsonqt::int64Field(reply, "acknowledged_revision", -1);
        if (acked >= 0) {
            m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision, static_cast<quint64>(acked));
        }
        finishReadyTransition();
    }, /*internal=*/true);
}

void RuntimeIpcClient::finishReadyTransition()
{
    const auto guard = m_alive.token();
    setState(State::Ready);
    if (!guard || m_state != State::Ready) {
        return;
    }
    flushQueuedCommands();
    if (!guard || m_state != State::Ready) {
        return;
    }
    ready();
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

    const auto guard = m_alive.token();
    qsizetype newline = -1;
    while (guard && epoch == m_connectionEpoch
           && (newline = m_readBuffer.indexOf('\n')) >= 0) {
        if (newline > m_options.maxInboundLineBytes) {
            const QString msg = QStringLiteral("IPC message exceeded maximum inbound line size");
            teardownSocket(QStringLiteral("protocol-error"), msg, /*emitDisconnectedSignal=*/false);
            if (guard) {
                protocolError(msg);
                disconnected();
            }
            return;
        }
        const QByteArray line = m_readBuffer.left(newline).trimmed();
        m_readBuffer.remove(0, newline + 1);
        if (line.isEmpty()) {
            continue;
        }

        const auto parsed = muzaiten::jsonqt::parseJsonObject(line);
        if (!parsed) {
            protocolError(QStringLiteral("Malformed JSON message from muzaiten runtime: %1")
                              .arg(parsed.error()));
            continue;
        }
        handleMessage(epoch, *parsed);
    }

    if (guard && epoch == m_connectionEpoch && m_readBuffer.size() > m_options.maxInboundLineBytes) {
        const QString msg = QStringLiteral("IPC stream exceeded maximum inbound buffer size");
        teardownSocket(QStringLiteral("protocol-error"), msg, /*emitDisconnectedSignal=*/false);
        if (guard) {
            protocolError(msg);
            disconnected();
        }
        return;
    }

    if (guard && epoch == m_connectionEpoch) {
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
    const auto guard = m_alive.token();
    transportError(errorString);
    if (!guard || epoch != m_connectionEpoch) {
        return;
    }
    if (!isConnected()) {
        teardownSocket(QStringLiteral("transport-error"), errorString, /*emitDisconnectedSignal=*/true);
    }
}

void RuntimeIpcClient::updateMetadataFromPayload(const muzaiten::native::Json &payload)
{
    namespace jsonqt = muzaiten::jsonqt;
    if (jsonqt::hasField(payload, "incarnation")) {
        const qint64 inc = jsonqt::int64Field(payload, "incarnation", 0);
        if (inc > 0) {
            m_incarnation = static_cast<quint64>(inc);
        }
    }
    if (jsonqt::hasField(payload, "generation")) {
        const QString gen = jsonqt::qstr(payload, "generation");
        if (!gen.isEmpty()) {
            m_negotiatedGeneration = gen;
        }
    }
    if (jsonqt::hasField(payload, "effect_watermark")) {
        const qint64 rev = jsonqt::int64Field(payload, "effect_watermark", -1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<quint64>(rev));
        }
    }
    if (jsonqt::hasField(payload, "current_revision")) {
        const qint64 rev = jsonqt::int64Field(payload, "current_revision", -1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<quint64>(rev));
        }
    }
    if (!jsonqt::hasField(payload, "queue_revision") && jsonqt::hasField(payload, "revision")) {
        const qint64 rev = jsonqt::int64Field(payload, "revision", -1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<quint64>(rev));
        }
    }
}

void RuntimeIpcClient::handleMessage(quint64 epoch, const muzaiten::native::Json &message)
{
    updateMetadataFromPayload(message);
    if (muzaiten::jsonqt::hasField(message, "ok")) {
        handleReply(epoch, message);
    } else {
        handleEvent(epoch, message);
    }
}

void RuntimeIpcClient::handleReply(quint64 epoch, const muzaiten::native::Json &reply)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    if (m_inFlight.isEmpty()) {
        protocolError(QStringLiteral("Received unexpected IPC reply with no pending command"));
        return;
    }
    PendingCommand pending = m_inFlight.dequeue();
    if (pending.callback) {
        pending.callback(reply);
    }
}

void RuntimeIpcClient::handleEvent(quint64 epoch, const muzaiten::native::Json &event)
{
    namespace jsonqt = muzaiten::jsonqt;
    if (epoch != m_connectionEpoch) {
        return;
    }
    const auto guard = m_alive.token();
    const QString type = jsonqt::qstr(event, "type");
    eventReceived(event);
    if (!guard || epoch != m_connectionEpoch) {
        return;
    }

    if (type == QLatin1String("rebase-required") || type == QLatin1String("rebase_required")) {
        const quint64 acked = static_cast<quint64>(std::max<qint64>(
            0, jsonqt::int64Field(event, "acknowledged_revision", 0)));
        const quint64 current = static_cast<quint64>(std::max<qint64>(
            0, jsonqt::int64Field(event, "current_revision", 0)));
        const quint64 dropped = static_cast<quint64>(std::max<qint64>(
            0, jsonqt::int64Field(event, "dropped_deltas", 0)));
        triggerRebaseRecovery(epoch, acked, current, dropped);
        return;
    }

    if (m_options.autoAckEvents && m_state == State::Ready && !m_rebaseInFlight) {
        const qint64 rev = jsonqt::int64Field(event, "revision", -1);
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
    const auto guard = m_alive.token();
    rebaseRequired(acknowledgedRevision, currentRevision, droppedDeltas);
    if (!guard || epoch != m_connectionEpoch || !m_options.autoRebaseOnRequired || m_state != State::Ready) {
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
                     [this, epoch](const muzaiten::native::Json &reply) {
                         namespace jsonqt = muzaiten::jsonqt;
                         if (epoch != m_connectionEpoch) {
                             return;
                         }
                         const auto guard = m_alive.token();
                         m_rebaseInFlight = false;
                         if (jsonqt::boolField(reply, "ok", false)) {
                             const qint64 wm = jsonqt::int64Field(reply, "effect_watermark", -1);
                             if (wm >= 0) {
                                 m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision,
                                                                       static_cast<quint64>(wm));
                             }
                             rebased(reply);
                         } else {
                             rebaseFailed(
                                 jsonqt::qstr(reply, "code", QStringLiteral("rebase-failed")),
                                 jsonqt::qstr(reply, "error", QStringLiteral("Sliced sync rebase failed")));
                         }
                         if (guard && epoch == m_connectionEpoch
                             && m_rebasePendingAgain && m_options.autoRebaseOnRequired && m_state == State::Ready) {
                             startRebaseSync(epoch);
                         }
                     });
}
