#include "ipc/RuntimeIpcClient.h"

#include "ipc/IpcSocket.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Sockets.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

muzaiten::native::Json toStringArray(const std::vector<std::string> &items)
{
    muzaiten::native::Json arr = muzaiten::native::Json::array();
    for (const auto &s : items) {
        arr.push_back(s);
    }
    return arr;
}

} // namespace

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
    std::uint32_t events = 0;
    if (m_connecting) {
        events = EPOLLOUT;
    } else if (m_connected) {
        events = EPOLLIN | (m_watchWrite ? static_cast<std::uint32_t>(EPOLLOUT) : 0u);
    }
    if (events != 0u) {
        m_loop->updateFd(m_fd, events);
    }
}

void RuntimeIpcClient::ensurePersistentIdentity()
{
    m_options.clientId = muzaiten::native::trim(m_options.clientId);
    m_options.actorId = muzaiten::native::trim(m_options.actorId);
    if (m_options.clientId.empty()) {
        m_options.clientId = "ipc-" + muzaiten::native::randomUuidV4();
    }
    if (m_options.actorId.empty()) {
        m_options.actorId = m_options.clientId;
    }
    m_options.maxInboundLineBytes = std::max<std::size_t>(64 * 1024, m_options.maxInboundLineBytes);
}

void RuntimeIpcClient::setOptions(Options options)
{
    const std::string prevClientId = m_options.clientId;
    const std::string prevActorId = m_options.actorId;
    m_options = std::move(options);
    if (muzaiten::native::trim(m_options.clientId).empty()) {
        m_options.clientId = prevClientId;
    }
    if (muzaiten::native::trim(m_options.actorId).empty()) {
        m_options.actorId = m_options.clientId == prevClientId ? prevActorId : m_options.clientId;
    }
    ensurePersistentIdentity();
}

void RuntimeIpcClient::setClientIdentity(std::string_view clientId, std::string_view actorId)
{
    m_options.clientId = muzaiten::native::trim(clientId);
    m_options.actorId = muzaiten::native::trim(actorId);
    ensurePersistentIdentity();
}

void RuntimeIpcClient::setAccessTier(std::optional<muzaiten::AccessTier> tier, std::optional<bool> interactive)
{
    m_options.accessTier = tier;
    m_options.interactive = interactive;
}

void RuntimeIpcClient::setStoreGeneration(std::string_view storeGeneration, bool requireGeneration)
{
    m_options.storeGeneration = muzaiten::native::trim(storeGeneration);
    m_options.requireGeneration = requireGeneration;
}

void RuntimeIpcClient::setSubscribeDomains(const std::vector<std::string> &domains)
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

std::string RuntimeIpcClient::clientId() const
{
    return !m_negotiatedClientId.empty() ? m_negotiatedClientId : m_options.clientId;
}

std::string RuntimeIpcClient::actorId() const
{
    return !m_negotiatedActorId.empty() ? m_negotiatedActorId : m_options.actorId;
}

void RuntimeIpcClient::setState(State next)
{
    if (m_state == next) {
        return;
    }
    m_state = next;
    stateChanged(m_state);
}

muzaiten::native::Json RuntimeIpcClient::errorReply(std::string_view code, std::string_view message)
{
    return {
        {"ok", false},
        {"code", std::string(code)},
        {"error", std::string(message)},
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

void RuntimeIpcClient::failCommands(std::deque<PendingCommand> &queue, std::string_view code, std::string_view message)
{
    if (queue.empty()) {
        return;
    }
    std::deque<PendingCommand> drained;
    drained.swap(queue);
    const muzaiten::native::Json reply = errorReply(code, message);
    const auto guard = m_alive.token();
    while (!drained.empty()) {
        PendingCommand pending = std::move(drained.front());
        drained.pop_front();
        if (pending.callback) {
            pending.callback(reply);
            if (!guard) {
                return;
            }
        }
    }
}

void RuntimeIpcClient::teardownSocket(std::string_view failCode, std::string_view failMessage, bool emitDisconnectedSignal)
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

    std::deque<PendingCommand> inFlight;
    inFlight.swap(m_inFlight);
    std::deque<PendingCommand> queued;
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

void RuntimeIpcClient::connectToRuntime(std::string_view stateDir)
{
    connectToSocket(IpcSocket::serverPath(stateDir));
}

void RuntimeIpcClient::attachConnectedNotifiers(std::uint64_t epoch)
{
    m_watchWrite = m_writeOffset < m_writeBuffer.size();
    const std::uint32_t events = EPOLLIN | (m_watchWrite ? static_cast<std::uint32_t>(EPOLLOUT) : 0u);
    if (!m_fdWatched) {
        m_fdWatched = m_loop->addFd(m_fd, events, [this, alive = m_alive.token(), epoch](std::uint32_t revents) {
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

void RuntimeIpcClient::connectToSocket(std::string_view socketPath)
{
    ensurePersistentIdentity();
    const std::string trimmedPath(muzaiten::native::trim(socketPath));
    if (m_fd >= 0 || m_state != State::Disconnected) {
        teardownSocket("reconnecting",
                       "IPC connection replaced by a new connection attempt",
                       /*emitDisconnectedSignal=*/false);
    }

    m_socketPath = trimmedPath;
    std::string socketError;
    if (!IpcSocket::validateSocketPath(m_socketPath, &socketError)) {
        transportError(socketError);
        return;
    }

    const std::uint64_t epoch = ++m_connectionEpoch;
    setState(State::Connecting);

    auto res = muzaiten::native::connectUnixNonBlocking(m_socketPath);
    if (res.fd < 0) {
        const std::string errText = !res.errorString.empty()
            ? res.errorString
            : std::string("IPC socket error");
        onSocketError(epoch, /*isPeerClosed=*/false, errText);
        return;
    }

    m_fd = res.fd;
    if (res.inProgress) {
        m_connecting = true;
        m_connected = false;
        m_watchWrite = true;
        m_fdWatched = m_loop->addFd(m_fd, EPOLLOUT, [this, alive = m_alive.token(), epoch](std::uint32_t revents) {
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
    if (m_socketPath.empty()) {
        return false;
    }
    const std::string target = m_socketPath;
    connectToSocket(target);
    return true;
}

void RuntimeIpcClient::disconnectFromRuntime()
{
    teardownSocket("disconnected",
                   "Disconnected from muzaiten runtime",
                   /*emitDisconnectedSignal=*/true);
}

bool RuntimeIpcClient::flushWriteBuffer()
{
    if (!isConnected()) {
        return false;
    }
    while (m_writeOffset < m_writeBuffer.size()) {
        const std::size_t remaining = m_writeBuffer.size() - m_writeOffset;
        const ssize_t n = ::send(m_fd, m_writeBuffer.data() + m_writeOffset, remaining, MSG_NOSIGNAL);
        if (n > 0) {
            m_writeOffset += static_cast<std::size_t>(n);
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
            m_writeBuffer.erase(0, m_writeOffset);
            m_writeOffset = 0;
        }
        if (!m_watchWrite) {
            m_watchWrite = true;
            updateSocketWatch();
        }
    }
    return true;
}

bool RuntimeIpcClient::writeCommandImmediate(std::string_view command, const muzaiten::native::Json &args,
                                             ReplyCallback callback, bool internal)
{
    using muzaiten::native::Json;
    if (!isConnected()) {
        if (callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(callback)]() {
                if (!alive) return;
                cb(errorReply("not-connected", "Not connected to muzaiten runtime"));
            });
        }
        return false;
    }

    const Json safeArgs = args.is_object() ? args : Json::object();
    Json envelope{
        {"command", std::string(command)},
        {"args", safeArgs},
    };
    if (!m_options.storeGeneration.empty() && !safeArgs.contains("store_generation")) {
        envelope["store_generation"] = m_options.storeGeneration;
    }

    std::string frame = muzaiten::native::dumpJson(envelope);
    frame.push_back('\n');
    m_inFlight.push_back(PendingCommand{std::string(command), safeArgs, std::move(callback), internal});
    const std::size_t priorSize = m_writeBuffer.size();
    m_writeBuffer.append(frame);
    if (!flushWriteBuffer()) {
        const int err = errno;
        m_writeBuffer.resize(priorSize);
        PendingCommand failed = std::move(m_inFlight.back());
        m_inFlight.pop_back();
        const std::string errText = std::strerror(err);
        if (failed.callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(failed.callback), errText]() {
                if (!alive) return;
                cb(errorReply("write-failed", errText));
            });
        }
        return false;
    }
    return true;
}

void RuntimeIpcClient::flushQueuedCommands()
{
    while (m_state == State::Ready && !m_queued.empty()) {
        PendingCommand next = std::move(m_queued.front());
        m_queued.pop_front();
        writeCommandImmediate(next.command, next.args, std::move(next.callback), next.internal);
    }
}

bool RuntimeIpcClient::sendCommand(std::string_view command, const muzaiten::native::Json &args, ReplyCallback callback)
{
    if (muzaiten::native::trim(command).empty()) {
        if (callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(callback)]() {
                if (!alive) return;
                cb(errorReply("invalid-request", "IPC command name must not be empty"));
            });
        }
        return false;
    }

    if (m_state == State::Disconnected) {
        if (callback) {
            m_loop->post([alive = m_alive.token(), cb = std::move(callback)]() {
                if (!alive) return;
                cb(errorReply("not-connected", "Not connected to muzaiten runtime"));
            });
        }
        return false;
    }

    if (m_state == State::Ready) {
        return writeCommandImmediate(command, args, std::move(callback), /*internal=*/false);
    }

    m_queued.push_back(PendingCommand{std::string(command), args, std::move(callback), /*internal=*/false});
    return true;
}

bool RuntimeIpcClient::subscribe(const std::vector<std::string> &domains, std::optional<std::uint64_t> sinceRevision,
                                 ReplyCallback callback)
{
    using muzaiten::native::Json;
    const auto &effectiveDomains = domains.empty() ? m_options.subscribeDomains : domains;
    Json args{
        {"domains", toStringArray(effectiveDomains)},
    };
    if (sinceRevision.has_value()) {
        args["since_revision"] = static_cast<std::int64_t>(*sinceRevision);
    }
    const std::uint64_t epoch = m_connectionEpoch;
    return sendCommand("subscribe", args,
                       [this, epoch, cb = std::move(callback)](const Json &reply) {
                           if (epoch == m_connectionEpoch && muzaiten::native::getBool(reply, "ok", false)) {
                               m_subscribed = muzaiten::native::getBool(reply, "subscribed", true);
                           }
                           if (cb) {
                               cb(reply);
                           }
                       });
}

bool RuntimeIpcClient::requestRuntimeInfo(ReplyCallback callback)
{
    return sendCommand("runtime-info", muzaiten::native::Json::object(), std::move(callback));
}

bool RuntimeIpcClient::requestStatus(ReplyCallback callback)
{
    return sendCommand("status", muzaiten::native::Json::object(), std::move(callback));
}

bool RuntimeIpcClient::requestDiagnostics(ReplyCallback callback)
{
    return sendCommand("ipc-diagnostics", muzaiten::native::Json::object(), std::move(callback));
}

bool RuntimeIpcClient::requestQueueSlice(int offset, int limit, bool aroundCurrent, ReplyCallback callback)
{
    return sendCommand("queue", buildSliceArgs(offset, limit, aroundCurrent), std::move(callback));
}

bool RuntimeIpcClient::requestSyncSlice(int offset, int limit, bool aroundCurrent, ReplyCallback callback)
{
    return sendCommand("sync", buildSliceArgs(offset, limit, aroundCurrent), std::move(callback));
}

bool RuntimeIpcClient::setRepeatMode(std::string_view mode, ReplyCallback callback)
{
    return sendCommand("repeat",
                       muzaiten::native::Json{{"mode", muzaiten::native::toLowerAscii(muzaiten::native::trim(mode))}},
                       std::move(callback));
}

bool RuntimeIpcClient::setShuffleMode(std::string_view mode, ReplyCallback callback)
{
    return sendCommand("shuffle",
                       muzaiten::native::Json{{"mode", muzaiten::native::toLowerAscii(muzaiten::native::trim(mode))}},
                       std::move(callback));
}

bool RuntimeIpcClient::acknowledgeRevision(std::uint64_t revision, ReplyCallback callback)
{
    using muzaiten::native::Json;
    const std::uint64_t epoch = m_connectionEpoch;
    const Json args{
        {"revision", static_cast<std::int64_t>(revision)},
    };
    return sendCommand("ack", args,
                       [this, epoch, revision, cb = std::move(callback)](const Json &reply) {
                           const auto guard = m_alive.token();
                           if (epoch == m_connectionEpoch && muzaiten::native::getBool(reply, "ok", false)) {
                               const std::int64_t acked = muzaiten::native::getInt64(
                                   reply, "acknowledged_revision", static_cast<std::int64_t>(revision));
                               if (acked >= 0) {
                                   m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision,
                                                                         static_cast<std::uint64_t>(acked));
                               }
                               if (muzaiten::native::getBool(reply, "rebase_required", false)) {
                                   const std::uint64_t currentRev = static_cast<std::uint64_t>(std::max<std::int64_t>(
                                       0, muzaiten::native::getInt64(reply, "current_revision", 0)));
                                   const std::uint64_t dropped = static_cast<std::uint64_t>(std::max<std::int64_t>(
                                       0, muzaiten::native::getInt64(reply, "dropped_deltas", 0)));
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
    return sendCommand("runtime-shutdown",
                       muzaiten::native::Json{{"wait", wait}},
                       std::move(callback));
}

void RuntimeIpcClient::onSocketConnected(std::uint64_t epoch)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    setState(State::Handshaking);
    beginHandshake();
}

void RuntimeIpcClient::onSocketWriteReady(std::uint64_t epoch)
{
    if (epoch != m_connectionEpoch || m_fd < 0) {
        return;
    }
    if (m_connecting) {
        auto [soErr, soMsg] = muzaiten::native::finishNonBlockingConnect(m_fd);
        m_connecting = false;
        if (soErr != muzaiten::native::SocketError::None) {
            const std::string errText = !soMsg.empty()
                ? soMsg
                : std::string("IPC socket connect error");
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
            onSocketError(epoch, /*isPeerClosed=*/false, std::strerror(err));
        }
    }
}

void RuntimeIpcClient::beginHandshake()
{
    using muzaiten::native::Json;
    ensurePersistentIdentity();
    Json args{
        {"client_id", m_options.clientId},
        {"actor_id", m_options.actorId},
    };
    if (m_options.accessTier.has_value()) {
        args["access_tier"] = std::string(muzaiten::accessTierName(*m_options.accessTier));
        if (m_options.interactive.has_value()) {
            args["interactive"] = *m_options.interactive;
        }
    }
    if (m_options.requireGeneration) {
        args["require_generation"] = true;
    }

    const std::uint64_t epoch = m_connectionEpoch;
    writeCommandImmediate("hello", args, [this, epoch](const Json &reply) {
        if (epoch != m_connectionEpoch) {
            return;
        }
        if (!muzaiten::native::getBool(reply, "ok", false)) {
            const std::string code = muzaiten::native::getString(reply, "code", "handshake-failed");
            const std::string err = muzaiten::native::getString(reply, "error", "IPC hello failed");
            const auto guard = m_alive.token();
            teardownSocket(code, err, /*emitDisconnectedSignal=*/false);
            if (guard) {
                handshakeFailed(code, err);
                disconnected();
            }
            return;
        }
        const std::string cid = muzaiten::native::getString(reply, "client_id");
        const std::string aid = muzaiten::native::getString(reply, "actor_id");
        if (!cid.empty()) {
            m_negotiatedClientId = cid;
        }
        if (!aid.empty()) {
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
    using muzaiten::native::Json;
    Json args{
        {"domains", toStringArray(m_options.subscribeDomains)},
    };
    if (m_options.sinceRevision.has_value()) {
        args["since_revision"] = static_cast<std::int64_t>(*m_options.sinceRevision);
    } else if (m_lastSeenRevision > 0) {
        args["since_revision"] = static_cast<std::int64_t>(m_lastSeenRevision);
    }

    const std::uint64_t epoch = m_connectionEpoch;
    writeCommandImmediate("subscribe", args, [this, epoch](const Json &reply) {
        if (epoch != m_connectionEpoch) {
            return;
        }
        if (!muzaiten::native::getBool(reply, "ok", false)) {
            const std::string code = muzaiten::native::getString(reply, "code", "subscribe-failed");
            const std::string err = muzaiten::native::getString(reply, "error", "IPC subscribe failed");
            const auto guard = m_alive.token();
            teardownSocket(code, err, /*emitDisconnectedSignal=*/false);
            if (guard) {
                handshakeFailed(code, err);
                disconnected();
            }
            return;
        }
        m_subscribed = muzaiten::native::getBool(reply, "subscribed", true);
        const std::int64_t acked = muzaiten::native::getInt64(reply, "acknowledged_revision", -1);
        if (acked >= 0) {
            m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision, static_cast<std::uint64_t>(acked));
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

void RuntimeIpcClient::onSocketReadyRead(std::uint64_t epoch)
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
            m_readBuffer.append(chunk, static_cast<std::size_t>(n));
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
    std::size_t newline = std::string::npos;
    while (guard && epoch == m_connectionEpoch
           && (newline = m_readBuffer.find('\n')) != std::string::npos) {
        if (newline > m_options.maxInboundLineBytes) {
            const std::string msg = "IPC message exceeded maximum inbound line size";
            teardownSocket("protocol-error", msg, /*emitDisconnectedSignal=*/false);
            if (guard) {
                protocolError(msg);
                disconnected();
            }
            return;
        }
        const std::string line(muzaiten::native::trim(std::string_view(m_readBuffer).substr(0, newline)));
        m_readBuffer.erase(0, newline + 1);
        if (line.empty()) {
            continue;
        }

        const auto parsed = muzaiten::native::parseJson(line);
        if (!parsed || !parsed->is_object()) {
            // Replies are matched by order. A line that cannot be read may have
            // been one, so every later reply could reach the wrong request.
            const std::string msg = "Malformed JSON message from muzaiten runtime: "
                + (!parsed ? parsed.error() : std::string("expected JSON object"));
            teardownSocket("protocol-error", msg, /*emitDisconnectedSignal=*/false);
            if (guard) {
                protocolError(msg);
            }
            if (guard) {
                disconnected();
            }
            return;
        }
        handleMessage(epoch, *parsed);
    }

    if (guard && epoch == m_connectionEpoch && m_readBuffer.size() > m_options.maxInboundLineBytes) {
        const std::string msg = "IPC stream exceeded maximum inbound buffer size";
        teardownSocket("protocol-error", msg, /*emitDisconnectedSignal=*/false);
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
                onSocketError(epoch, /*isPeerClosed=*/false, std::strerror(readErr));
            }
        }
    }
}

void RuntimeIpcClient::onSocketDisconnected(std::uint64_t epoch)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    teardownSocket("disconnected",
                   "IPC server closed the connection",
                   /*emitDisconnectedSignal=*/true);
}

void RuntimeIpcClient::onSocketError(std::uint64_t epoch, bool isPeerClosed, std::string_view errorString)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    if (isPeerClosed) {
        return;
    }
    const std::string err(errorString);
    const auto guard = m_alive.token();
    transportError(err);
    if (!guard || epoch != m_connectionEpoch) {
        return;
    }
    if (!isConnected()) {
        teardownSocket("transport-error", err, /*emitDisconnectedSignal=*/true);
    }
}

void RuntimeIpcClient::updateMetadataFromPayload(const muzaiten::native::Json &payload)
{
    if (muzaiten::native::findField(payload, "incarnation") != nullptr) {
        const std::int64_t inc = muzaiten::native::getInt64(payload, "incarnation", 0);
        if (inc > 0) {
            m_incarnation = static_cast<std::uint64_t>(inc);
        }
    }
    if (muzaiten::native::findField(payload, "generation") != nullptr) {
        const std::string gen = muzaiten::native::getString(payload, "generation");
        if (!gen.empty()) {
            m_negotiatedGeneration = gen;
        }
    }
    if (muzaiten::native::findField(payload, "effect_watermark") != nullptr) {
        const std::int64_t rev = muzaiten::native::getInt64(payload, "effect_watermark", -1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<std::uint64_t>(rev));
        }
    }
    if (muzaiten::native::findField(payload, "current_revision") != nullptr) {
        const std::int64_t rev = muzaiten::native::getInt64(payload, "current_revision", -1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<std::uint64_t>(rev));
        }
    }
    if (muzaiten::native::findField(payload, "queue_revision") == nullptr
        && muzaiten::native::findField(payload, "revision") != nullptr) {
        const std::int64_t rev = muzaiten::native::getInt64(payload, "revision", -1);
        if (rev >= 0) {
            m_lastSeenRevision = std::max(m_lastSeenRevision, static_cast<std::uint64_t>(rev));
        }
    }
}

void RuntimeIpcClient::handleMessage(std::uint64_t epoch, const muzaiten::native::Json &message)
{
    updateMetadataFromPayload(message);
    if (muzaiten::native::findField(message, "ok") != nullptr) {
        handleReply(epoch, message);
    } else {
        handleEvent(epoch, message);
    }
}

void RuntimeIpcClient::handleReply(std::uint64_t epoch, const muzaiten::native::Json &reply)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    if (m_inFlight.empty()) {
        protocolError("Received unexpected IPC reply with no pending command");
        return;
    }
    PendingCommand pending = std::move(m_inFlight.front());
    m_inFlight.pop_front();
    if (pending.callback) {
        pending.callback(reply);
    }
}

void RuntimeIpcClient::handleEvent(std::uint64_t epoch, const muzaiten::native::Json &event)
{
    if (epoch != m_connectionEpoch) {
        return;
    }
    const auto guard = m_alive.token();
    const std::string type = muzaiten::native::getString(event, "type");
    eventReceived(event);
    if (!guard || epoch != m_connectionEpoch) {
        return;
    }

    if (type == "rebase-required" || type == "rebase_required") {
        const std::uint64_t acked = static_cast<std::uint64_t>(std::max<std::int64_t>(
            0, muzaiten::native::getInt64(event, "acknowledged_revision", 0)));
        const std::uint64_t current = static_cast<std::uint64_t>(std::max<std::int64_t>(
            0, muzaiten::native::getInt64(event, "current_revision", 0)));
        const std::uint64_t dropped = static_cast<std::uint64_t>(std::max<std::int64_t>(
            0, muzaiten::native::getInt64(event, "dropped_deltas", 0)));
        triggerRebaseRecovery(epoch, acked, current, dropped);
        return;
    }

    if (m_options.autoAckEvents && m_state == State::Ready && !m_rebaseInFlight) {
        const std::int64_t rev = muzaiten::native::getInt64(event, "revision", -1);
        if (rev > 0 && static_cast<std::uint64_t>(rev) > m_lastAcknowledgedRevision) {
            acknowledgeRevision(static_cast<std::uint64_t>(rev));
        }
    }
}

void RuntimeIpcClient::triggerRebaseRecovery(std::uint64_t epoch, std::uint64_t acknowledgedRevision,
                                             std::uint64_t currentRevision, std::uint64_t droppedDeltas)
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

void RuntimeIpcClient::startRebaseSync(std::uint64_t epoch)
{
    m_rebaseInFlight = true;
    m_rebasePendingAgain = false;
    requestSyncSlice(m_options.rebaseSliceOffset,
                     m_options.rebaseSliceLimit,
                     m_options.rebaseSliceAroundCurrent,
                     [this, epoch](const muzaiten::native::Json &reply) {
                         if (epoch != m_connectionEpoch) {
                             return;
                         }
                         const auto guard = m_alive.token();
                         m_rebaseInFlight = false;
                         if (muzaiten::native::getBool(reply, "ok", false)) {
                             const std::int64_t wm = muzaiten::native::getInt64(reply, "effect_watermark", -1);
                             if (wm >= 0) {
                                 m_lastAcknowledgedRevision = std::max(m_lastAcknowledgedRevision,
                                                                       static_cast<std::uint64_t>(wm));
                             }
                             rebased(reply);
                         } else {
                             rebaseFailed(
                                 muzaiten::native::getString(reply, "code", "rebase-failed"),
                                 muzaiten::native::getString(reply, "error", "Sliced sync rebase failed"));
                         }
                         if (guard && epoch == m_connectionEpoch
                             && m_rebasePendingAgain && m_options.autoRebaseOnRequired && m_state == State::Ready) {
                             startRebaseSync(epoch);
                         }
                     });
}
