#include "ipc/IpcServer.h"
#include "core/QtEventLoopBridge.h"
#include "ipc/IpcSocket.h"
#include "native/Crypto.h"
#include "native/Fs.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

class IpcServer::ClientConnection final {
public:
    ClientConnection(int socketFd, muzaiten::native::EventLoop *eventLoop)
        : fd(socketFd)
        , loop(eventLoop)
    {
    }

    ~ClientConnection()
    {
        abortNow();
    }

    ClientConnection(const ClientConnection &) = delete;
    ClientConnection &operator=(const ClientConnection &) = delete;

    qsizetype bytesToWrite() const noexcept
    {
        return outbound.size() - outboundOffset;
    }

    bool isConnected() const noexcept
    {
        return connected && fd >= 0;
    }

    void updateWatch() noexcept
    {
        if (!fdWatched || fd < 0 || loop == nullptr) {
            return;
        }
        const uint32_t events = (readEnabled ? static_cast<uint32_t>(EPOLLIN) : 0u)
            | (writeEnabled ? static_cast<uint32_t>(EPOLLOUT) : 0u);
        if (events == 0u) {
            loop->removeFd(fd);
            fdWatched = false;
        } else {
            loop->updateFd(fd, events);
        }
    }

    void setReadEnabled(bool enabled) noexcept
    {
        if (readEnabled == enabled) {
            return;
        }
        readEnabled = enabled;
        updateWatch();
    }

    void setWriteEnabled(bool enabled) noexcept
    {
        if (writeEnabled == enabled) {
            return;
        }
        writeEnabled = enabled;
        updateWatch();
    }

    // Attempts to write queued outbound bytes to the kernel socket buffer.
    // Returns false if the peer closed or a fatal socket error occurred.
    bool flushOutbound(bool *wroteAnyOut = nullptr)
    {
        if (wroteAnyOut != nullptr) {
            *wroteAnyOut = false;
        }
        if (!isConnected()) {
            return false;
        }
        while (outboundOffset < outbound.size()) {
            const qsizetype remaining = outbound.size() - outboundOffset;
            const ssize_t n = ::send(fd, outbound.constData() + outboundOffset,
                                     static_cast<size_t>(remaining), MSG_NOSIGNAL);
            if (n > 0) {
                outboundOffset += static_cast<qsizetype>(n);
                if (wroteAnyOut != nullptr) {
                    *wroteAnyOut = true;
                }
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }
            connected = false;
            disableNotifiers();
            return false;
        }
        if (outboundOffset >= outbound.size()) {
            outbound.clear();
            outboundOffset = 0;
            setWriteEnabled(false);
        } else {
            if (outboundOffset >= 64 * 1024) {
                outbound.remove(0, outboundOffset);
                outboundOffset = 0;
            }
            setWriteEnabled(true);
        }
        return true;
    }

    bool writeAndFlush(const QByteArray &chunk)
    {
        if (!isConnected()) {
            return false;
        }
        if (chunk.isEmpty()) {
            return true;
        }
        if (outbound.isEmpty()) {
            qsizetype sent = 0;
            while (sent < chunk.size()) {
                const ssize_t n = ::send(fd, chunk.constData() + sent,
                                         static_cast<size_t>(chunk.size() - sent), MSG_NOSIGNAL);
                if (n > 0) {
                    sent += static_cast<qsizetype>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break;
                }
                connected = false;
                disableNotifiers();
                return false;
            }
            if (sent < chunk.size()) {
                outbound.append(chunk.constData() + sent, chunk.size() - sent);
                outboundOffset = 0;
                setWriteEnabled(true);
            }
            return true;
        }
        outbound.append(chunk);
        return flushOutbound();
    }

    void disableNotifiers() noexcept
    {
        readEnabled = false;
        writeEnabled = false;
        if (fdWatched && fd >= 0 && loop != nullptr) {
            loop->removeFd(fd);
            fdWatched = false;
        }
    }

    void abortNow() noexcept
    {
        alive.invalidate();
        connected = false;
        disableNotifiers();
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        outbound.clear();
        outboundOffset = 0;
    }

    int fd = -1;
    muzaiten::native::EventLoop *loop = nullptr;
    muzaiten::native::AliveGuard alive;
    bool fdWatched = false;
    bool readEnabled = true;
    bool writeEnabled = false;
    QByteArray outbound;
    qsizetype outboundOffset = 0;
    bool connected = true;
    bool closeAfterWrite = false;
    bool disconnectScheduled = false;
};

namespace {

// A desktop shell or standalone runtime host holds the profile lock across
// runtime startup, retries and teardown. Desktop shells (both in-process and
// remote-attached) also hold the per-profile desktop control lock so a second
// GUI cannot steal controlPath().
std::mutex ownerMutex;
QSet<QString> profileOwners;
QSet<QString> desktopOwners;

QJsonObject errorPayload(const QString &message, const QString &code = {})
{
    QJsonObject out{{QStringLiteral("error"), message}};
    if (!code.isEmpty()) {
        out.insert(QStringLiteral("code"), code);
    }
    return out;
}

QJsonValue envelopeValue(const QJsonObject &request, const QJsonObject &args, const QString &key)
{
    if (request.contains(key)) {
        return request.value(key);
    }
    if (args.contains(key)) {
        return args.value(key);
    }
    return QJsonValue::Undefined;
}

bool hasEnvelopeKey(const QJsonObject &request, const QJsonObject &args, const QString &key)
{
    return request.contains(key) || args.contains(key);
}

QByteArray computeCanonicalPayloadHash(const QString &command, const QJsonObject &args)
{
    QJsonObject stripped = args;
    static const QStringList envelopeKeys{
        QStringLiteral("request_id"),
        QStringLiteral("actor_id"),
        QStringLiteral("client_id"),
        QStringLiteral("store_generation"),
        QStringLiteral("incarnation"),
        QStringLiteral("command_id"),
        QStringLiteral("not_after_ms"),
        QStringLiteral("access_tier"),
    };
    for (const QString &k : envelopeKeys) {
        stripped.remove(k);
    }
    muzaiten::native::Sha256Hasher hash;
    const QByteArray cmdUtf8 = command.toUtf8();
    hash.update(std::string_view(cmdUtf8.constData(), static_cast<size_t>(cmdUtf8.size())));
    hash.update(std::string_view("\x1f", 1));
    const QByteArray body = QJsonDocument(stripped).toJson(QJsonDocument::Compact);
    hash.update(std::string_view(body.constData(), static_cast<size_t>(body.size())));
    const auto digest = hash.finalizeBytes();
    return QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
}

QString verifyLastFmAuthUrl(const QString &raw)
{
    const std::string s = raw.toStdString();
    constexpr std::string_view kPrefix = "https://www.last.fm/api/auth/?";
    if (!std::string_view(s).starts_with(kPrefix)) {
        return {};
    }
    const std::string_view rest = std::string_view(s).substr(kPrefix.size());
    if (rest.empty()) {
        return {};
    }
    for (const char c : rest) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F || c == '#' || c == '"' || c == '\'' || c == '<' || c == '>') {
            return {};
        }
    }
    const auto hexDigit = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    const auto decodePercent = [&](std::string_view sv, std::string &out) -> bool {
        out.clear();
        out.reserve(sv.size());
        for (size_t i = 0; i < sv.size(); ++i) {
            if (sv[i] == '%') {
                if (i + 2 >= sv.size()) return false;
                const int hi = hexDigit(sv[i + 1]);
                const int lo = hexDigit(sv[i + 2]);
                if (hi < 0 || lo < 0) return false;
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(sv[i]);
            }
        }
        return true;
    };
    size_t pos = 0;
    size_t itemCount = 0;
    std::string decodedKey;
    std::string decodedVal;
    std::string rebuilt(kPrefix);
    while (pos <= rest.size()) {
        const size_t amp = rest.find('&', pos);
        const std::string_view part = (amp == std::string_view::npos)
            ? rest.substr(pos)
            : rest.substr(pos, amp - pos);
        if (!part.empty()) {
            const size_t eq = part.find('=');
            const std::string_view keyPart = eq == std::string_view::npos ? part : part.substr(0, eq);
            const std::string_view valPart = eq == std::string_view::npos ? std::string_view{} : part.substr(eq + 1);
            if (!decodePercent(keyPart, decodedKey) || !decodePercent(valPart, decodedVal)) {
                return {};
            }
            if (decodedKey != "api_key" && decodedKey != "token") {
                return {};
            }
            if (itemCount > 0) rebuilt.push_back('&');
            rebuilt.append(muzaiten::native::urlEncodeComponent(decodedKey));
            if (eq != std::string_view::npos) {
                rebuilt.push_back('=');
                rebuilt.append(muzaiten::native::urlEncodeComponent(decodedVal));
            }
            ++itemCount;
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    if (itemCount == 0) {
        return {};
    }
    return QString::fromStdString(rebuilt);
}

} // namespace

IpcServer::ProfileLock::ProfileLock() = default;

IpcServer::ProfileLock::~ProfileLock()
{
    release();
}

bool IpcServer::ProfileLock::acquire(const QString &stateDir)
{
    release();
    const QString lockPath = IpcSocket::lockPath(stateDir);
    const std::lock_guard lock(ownerMutex);
    if (profileOwners.contains(stateDir)) {
        m_lastError = QStringLiteral("another muzaiten instance already owns %1").arg(lockPath);
        return false;
    }
    auto fileLock = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(lockPath.toStdString()));
    if (!fileLock->tryLock()) {
        m_lastError = QStringLiteral("another muzaiten instance already owns %1").arg(lockPath);
        return false;
    }
    m_lock = std::move(fileLock);
    m_stateDir = stateDir;
    m_lastError.clear();
    profileOwners.insert(stateDir);
    return true;
}

void IpcServer::ProfileLock::release()
{
    const std::lock_guard lock(ownerMutex);
    if (m_lock) {
        m_lock->unlock();
        m_lock.reset();
    }
    if (!m_stateDir.isEmpty()) {
        profileOwners.remove(m_stateDir);
        m_stateDir.clear();
    }
}

IpcServer::IpcServer(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::core::currentOrQtBridgedEventLoop())
    , m_redactor(&muzaiten::SecretRedactor::global())
{
}

IpcServer::~IpcServer()
{
    m_alive.invalidate();
    if (m_acceptWatched && m_server.fd() >= 0 && m_loop != nullptr) {
        m_loop->removeFd(m_server.fd());
        m_acceptWatched = false;
    }
    auto owned = std::exchange(m_ownedClients, {});
    m_clients.clear();
    m_byConnId.clear();
    m_buffers.clear();
    m_replyOrder.clear();
    for (auto &entry : owned) {
        if (entry != nullptr) {
            entry->abortNow();
        }
    }
    owned.clear();

    const std::lock_guard lock(ownerMutex);
    m_server.close();
    if (!m_desktopState.isEmpty()) profileOwners.remove(m_desktopState);
    if (!m_desktopRemoteState.isEmpty()) desktopOwners.remove(m_desktopRemoteState);
    if (m_desktopLock) {
        m_desktopLock->unlock();
        m_desktopLock.reset();
    }
}

void IpcServer::setLimits(ClientLimits limits)
{
    limits.maxRequestBytes = std::max<qsizetype>(1024, limits.maxRequestBytes);
    limits.maxOutboundBytes = std::max<qsizetype>(1024, limits.maxOutboundBytes);
    limits.maxReadyReplyBytes = std::max<qsizetype>(1024, limits.maxReadyReplyBytes);
    limits.maxPendingDeferredReplies = std::max(1, limits.maxPendingDeferredReplies);
    if (limits.maxPendingArtworkDeferredReplies > 0) {
        limits.maxPendingArtworkDeferredReplies = std::min(limits.maxPendingArtworkDeferredReplies,
                                                           limits.maxPendingDeferredReplies);
    } else {
        limits.maxPendingArtworkDeferredReplies = 0;
    }
    limits.maxDeltaBacklog = std::max(1, limits.maxDeltaBacklog);
    m_limits = limits;
}

void IpcServer::setRedactor(const muzaiten::SecretRedactor *redactor)
{
    m_redactor = redactor != nullptr ? redactor : &muzaiten::SecretRedactor::global();
}

void IpcServer::setDefaultCapabilities(muzaiten::ipc::ClientCapabilities capabilities)
{
    m_defaultCapabilities = capabilities;
}

bool IpcServer::listenForDesktop(const QString &stateDir)
{
    const std::lock_guard lock(ownerMutex);
    if (profileOwners.contains(stateDir)) {
        m_lastError = QStringLiteral("another muzaiten instance already owns %1").arg(IpcSocket::lockPath(stateDir));
        return false;
    }
    if (desktopOwners.contains(stateDir)) {
        m_lastError = QStringLiteral("another muzaiten desktop already owns %1").arg(IpcSocket::desktopLockPath(stateDir));
        return false;
    }
    auto desktopLock = std::make_unique<muzaiten::native::LockFile>(
        std::filesystem::path(IpcSocket::desktopLockPath(stateDir).toStdString()));
    if (!desktopLock->tryLock()) {
        m_lastError = QStringLiteral("another muzaiten desktop already owns %1").arg(IpcSocket::desktopLockPath(stateDir));
        return false;
    }
    if (!listen(IpcSocket::controlPath(stateDir), IpcSocket::lockPath(stateDir))) {
        desktopLock->unlock();
        return false;
    }
    m_desktopLock = std::move(desktopLock);
    m_desktopState = stateDir;
    m_desktopRemoteState = stateDir;
    profileOwners.insert(stateDir);
    desktopOwners.insert(stateDir);
    return true;
}

bool IpcServer::listenForDesktopRemote(const QString &stateDir)
{
    const std::lock_guard lock(ownerMutex);
    if (desktopOwners.contains(stateDir)) {
        m_lastError = QStringLiteral("another muzaiten desktop already owns %1").arg(IpcSocket::desktopLockPath(stateDir));
        return false;
    }
    if (!listen(IpcSocket::controlPath(stateDir), IpcSocket::desktopLockPath(stateDir))) {
        return false;
    }
    m_desktopRemoteState = stateDir;
    desktopOwners.insert(stateDir);
    return true;
}

bool IpcServer::listenForRuntime(const QString &stateDir)
{
    const std::lock_guard lock(ownerMutex);
    return listen(IpcSocket::serverPath(stateDir),
        profileOwners.contains(stateDir) ? QString{} : IpcSocket::lockPath(stateDir));
}

void IpcServer::setHandler(Handler handler)
{
    m_handler = std::move(handler);
}

QByteArray IpcServer::encodeReply(QJsonObject payload, bool hasRequestId, const QJsonValue &requestId,
                                  bool preserveLastFmAuthUrl) const
{
    QString verifiedLastFmAuthUrl;
    if (preserveLastFmAuthUrl && payload.value(QStringLiteral("url")).isString()) {
        verifiedLastFmAuthUrl = verifyLastFmAuthUrl(payload.value(QStringLiteral("url")).toString());
    }
    if (m_redactor != nullptr) {
        payload = m_redactor->redactJson(payload);
    }
    if (!verifiedLastFmAuthUrl.isEmpty()) {
        payload.insert(QStringLiteral("url"), verifiedLastFmAuthUrl);
    }
    const QString error = payload.take(QStringLiteral("error")).toString();
    payload.insert(QStringLiteral("ok"), error.isEmpty());
    if (!error.isEmpty()) {
        payload.insert(QStringLiteral("error"), error);
    }
    if (hasRequestId) {
        payload.insert(QStringLiteral("request_id"), requestId);
    }
    return QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n';
}

QByteArray IpcServer::encodeEvent(QJsonObject payload) const
{
    if (m_redactor != nullptr) {
        payload = m_redactor->redactJson(payload);
    }
    return QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n';
}

int IpcServer::effectiveArtworkDeferredLimit() const
{
    if (m_limits.maxPendingArtworkDeferredReplies > 0) {
        return std::min(m_limits.maxPendingArtworkDeferredReplies, m_limits.maxPendingDeferredReplies);
    }
    return std::min(48, std::max(1, (m_limits.maxPendingDeferredReplies * 3) / 8));
}

IpcServer::Reply IpcServer::deferReply(DisconnectHandler onDisconnect)
{
    return deferReply(DeferCategory::Interactive, std::move(onDisconnect));
}

IpcServer::Reply IpcServer::deferReply(DeferCategory category, DisconnectHandler onDisconnect)
{
    if (m_handlerCall == nullptr) {
        return {};
    }
    const auto order = m_replyOrder.find(m_handlerCall->socket);
    if (order == m_replyOrder.end()) {
        return {};
    }
    if (order->pendingDeferred >= m_limits.maxPendingDeferredReplies
        || (category == DeferCategory::BulkArtwork
            && order->pendingArtworkDeferred >= effectiveArtworkDeferredLimit())) {
        m_handlerCall->deferralRefused = true;
        ++m_stats.refusedDeferredReplies;
        return {};
    }
    m_handlerCall->deferred = true;
    ++order->pendingDeferred;
    order->deferredRequests.insert(m_handlerCall->request);
    if (category == DeferCategory::BulkArtwork) {
        ++order->pendingArtworkDeferred;
        order->artworkDeferredRequests.insert(m_handlerCall->request);
    }
    if (onDisconnect) {
        order->disconnectHandlers.insert(m_handlerCall->request, std::move(onDisconnect));
    }
    const bool isMultiplexed = m_handlerCall->context.hasRequestId;
    const QJsonValue requestId = m_handlerCall->context.requestId;
    const quint64 fifoSeq = m_handlerCall->fifoSeq;
    return [server = this, serverAlive = m_alive.token(),
            socket = m_handlerCall->socket, socketAlive = m_handlerCall->socket->alive.token(),
            request = m_handlerCall->request, fifoSeq, isMultiplexed, requestId](const QJsonObject &payload) {
        if (!serverAlive || !socketAlive) {
            return;
        }
        const QByteArray encoded = server->encodeReply(payload, isMultiplexed, requestId);
        if (isMultiplexed) {
            server->answerMultiplexed(socket, request, encoded);
        } else {
            server->answer(socket, request, fifoSeq, encoded);
        }
    };
}

IpcServer::Reply IpcServer::deferAuthUrlReply(DisconnectHandler onDisconnect)
{
    if (m_handlerCall == nullptr) {
        return {};
    }
    const auto order = m_replyOrder.find(m_handlerCall->socket);
    if (order == m_replyOrder.end()) {
        return {};
    }
    if (order->pendingDeferred >= m_limits.maxPendingDeferredReplies) {
        m_handlerCall->deferralRefused = true;
        ++m_stats.refusedDeferredReplies;
        return {};
    }
    m_handlerCall->deferred = true;
    ++order->pendingDeferred;
    order->deferredRequests.insert(m_handlerCall->request);
    if (onDisconnect) {
        order->disconnectHandlers.insert(m_handlerCall->request, std::move(onDisconnect));
    }
    const bool isMultiplexed = m_handlerCall->context.hasRequestId;
    const QJsonValue requestId = m_handlerCall->context.requestId;
    const quint64 fifoSeq = m_handlerCall->fifoSeq;
    return [server = this, serverAlive = m_alive.token(),
            socket = m_handlerCall->socket, socketAlive = m_handlerCall->socket->alive.token(),
            request = m_handlerCall->request, fifoSeq, isMultiplexed, requestId](const QJsonObject &payload) {
        if (!serverAlive || !socketAlive) {
            return;
        }
        const QByteArray encoded = server->encodeReply(payload, isMultiplexed, requestId, /*preserveLastFmAuthUrl=*/true);
        if (isMultiplexed) {
            server->answerMultiplexed(socket, request, encoded);
        } else {
            server->answer(socket, request, fifoSeq, encoded);
        }
    };
}

quint64 IpcServer::requester() const
{
    return currentIpcClientId();
}

bool IpcServer::isCurrentCallDeferralRefused() const
{
    return m_handlerCall != nullptr && m_handlerCall->deferralRefused;
}

const IpcServer::RequestContext *IpcServer::currentRequest() const
{
    return m_handlerCall ? &m_handlerCall->context : nullptr;
}

quint64 IpcServer::currentIpcClientId() const
{
    return m_handlerCall ? m_handlerCall->context.connectionId : 0;
}

bool IpcServer::isRequesterConnected(quint64 requester) const
{
    if (requester == 0) {
        return false;
    }
    ClientConnection *socket = m_byConnId.value(requester, nullptr);
    if (socket == nullptr || !m_replyOrder.contains(socket) || !socket->isConnected()) {
        return false;
    }
    pollfd pfd{};
    pfd.fd = socket->fd;
    pfd.events = 0;
    if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
        return false;
    }
    return true;
}

bool IpcServer::configureCurrentClient(const QString &clientId, const QString &actorId,
                                       std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps,
                                       std::optional<bool> requireGeneration,
                                       QString *errorCode, QString *errorMessage)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        if (errorCode) *errorCode = QStringLiteral("unavailable");
        if (errorMessage) *errorMessage = QStringLiteral("No active IPC client connection");
        return false;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        if (errorCode) *errorCode = QStringLiteral("unavailable");
        if (errorMessage) *errorMessage = QStringLiteral("IPC client session not found");
        return false;
    }
    if (requestedCaps.has_value()) {
        if (!it->capabilities.canNarrowTo(*requestedCaps)) {
            if (errorCode) *errorCode = QStringLiteral("unauthorized-tier");
            if (errorMessage) *errorMessage = QStringLiteral("Cannot escalate connection access tier");
            return false;
        }
        it->capabilities = it->capabilities.narrowTo(*requestedCaps);
        m_handlerCall->context.capabilities = it->capabilities;
    }
    if (!clientId.isEmpty()) {
        it->clientId = clientId;
        m_handlerCall->context.clientId = clientId;
        if (it->actorId.isEmpty() && actorId.isEmpty()) {
            it->actorId = clientId;
            m_handlerCall->context.actorId = clientId;
        }
    }
    if (!actorId.isEmpty()) {
        it->actorId = actorId;
        m_handlerCall->context.actorId = actorId;
    }
    if (requireGeneration.has_value()) {
        it->requireGeneration = it->requireGeneration || *requireGeneration;
        m_handlerCall->context.requireGeneration = it->requireGeneration;
    }
    return true;
}

void IpcServer::setCurrentClientSubscribed(bool subscribed, const QStringList &domains, quint64 initialAckRevision)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        return;
    }
    it->subscribed = subscribed;
    it->subscribedDomains.clear();
    for (const QString &domain : domains) {
        const QString trimmed = domain.trimmed().toLower();
        if (!trimmed.isEmpty()) {
            it->subscribedDomains.insert(trimmed);
        }
    }
    if (subscribed) {
        it->acknowledgedRevision = initialAckRevision;
        it->lastOfferedRevision = initialAckRevision;
        it->unackedDeltas = 0;
        it->rebaseRequired = false;
        it->rebaseNoticePending = false;
    }
}

bool IpcServer::acknowledgeCurrentClientRevision(quint64 revision, bool *rebaseRequiredOut,
                                                 quint64 *droppedDeltasOut)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return false;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        return false;
    }
    if (revision > it->acknowledgedRevision) {
        it->acknowledgedRevision = revision;
    }
    if (!it->rebaseRequired && it->acknowledgedRevision >= it->lastOfferedRevision) {
        it->unackedDeltas = 0;
    } else if (!it->rebaseRequired && it->unackedDeltas > 0) {
        it->unackedDeltas = std::max(0, it->unackedDeltas - 1);
    }
    if (rebaseRequiredOut != nullptr) {
        *rebaseRequiredOut = it->rebaseRequired;
    }
    if (droppedDeltasOut != nullptr) {
        *droppedDeltasOut = it->droppedDeltas;
    }
    return true;
}

quint64 IpcServer::clearCurrentClientRebase(quint64 rebasedRevision)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return 0;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        return 0;
    }
    const quint64 dropped = it->droppedDeltas;
    it->rebaseRequired = false;
    it->rebaseNoticePending = false;
    it->unackedDeltas = 0;
    it->acknowledgedRevision = std::max(it->acknowledgedRevision, rebasedRevision);
    it->lastOfferedRevision = std::max(it->lastOfferedRevision, rebasedRevision);
    it->latestSkippedRevision = 0;
    return dropped;
}

bool IpcServer::isCurrentClientSubscribed(const QString &domain) const
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return false;
    }
    const auto it = m_clients.constFind(m_handlerCall->socket);
    if (it == m_clients.cend() || !it->subscribed) {
        return false;
    }
    if (domain.isEmpty() || it->subscribedDomains.isEmpty()) {
        return true;
    }
    return it->subscribedDomains.contains(domain.toLower());
}

void IpcServer::publishEvent(const QString &domain, quint64 revision, const QJsonObject &eventPayload,
                             quint64 onlyClientId)
{
    if (m_clients.isEmpty()) {
        return;
    }
    const QString normalizedDomain = domain.trimmed().toLower();
    QJsonObject envelope = eventPayload;
    if (!envelope.contains(QStringLiteral("domain"))) {
        envelope.insert(QStringLiteral("domain"), normalizedDomain);
    }
    if (revision != 0 && !envelope.contains(QStringLiteral("revision"))) {
        envelope.insert(QStringLiteral("revision"), static_cast<qint64>(revision));
    }
    const QByteArray frame = encodeEvent(std::move(envelope));

    ClientConnection *targetSocket = onlyClientId != 0 ? m_byConnId.value(onlyClientId, nullptr) : nullptr;
    if (onlyClientId != 0 && targetSocket == nullptr) {
        return;
    }
    const auto sockets = m_clients.keys();
    for (ClientConnection *socket : sockets) {
        if (targetSocket != nullptr && socket != targetSocket) {
            continue;
        }
        auto clientIt = m_clients.find(socket);
        auto orderIt = m_replyOrder.find(socket);
        if (clientIt == m_clients.end() || orderIt == m_replyOrder.end()) {
            continue;
        }
        ClientSession &client = clientIt.value();
        if (!client.subscribed) {
            continue;
        }
        if (!client.subscribedDomains.isEmpty() && !client.subscribedDomains.contains(normalizedDomain)) {
            continue;
        }
        if (!socket->isConnected()) {
            continue;
        }
        if (client.rebaseRequired) {
            ++client.droppedDeltas;
            ++m_stats.totalDroppedDeltas;
            client.latestSkippedRevision = std::max(client.latestSkippedRevision, revision);
            continue;
        }
        const qsizetype currentQueued = socket->bytesToWrite() + orderIt->readyBytes;
        const bool overOutboundBytes = (currentQueued + frame.size()) > m_limits.maxOutboundBytes;
        const bool overDeltaBacklog = client.unackedDeltas >= m_limits.maxDeltaBacklog;
        if (overOutboundBytes || overDeltaBacklog) {
            client.rebaseRequired = true;
            client.rebaseNoticePending = true;
            ++client.rebaseTransitions;
            ++client.droppedDeltas;
            ++m_stats.totalRebaseTransitions;
            ++m_stats.totalDroppedDeltas;
            client.latestSkippedRevision = std::max(client.latestSkippedRevision, revision);
            tryFlushRebaseNotice(socket);
            continue;
        }
        if (!socket->writeAndFlush(frame)) {
            scheduleClientDisconnect(socket);
            continue;
        }
        const qsizetype queuedAfter = socket->bytesToWrite() + orderIt->readyBytes;
        client.peakOutboundBytes = std::max(client.peakOutboundBytes, queuedAfter);
        client.lastOfferedRevision = std::max(client.lastOfferedRevision, revision);
        ++client.unackedDeltas;
    }
}

bool IpcServer::sendEventToClient(quint64 clientId, const QJsonObject &eventPayload)
{
    if (clientId == 0 || m_clients.isEmpty()) {
        return false;
    }
    ClientConnection *targetSocket = m_byConnId.value(clientId, nullptr);
    if (targetSocket == nullptr || !targetSocket->isConnected()) {
        return false;
    }
    auto clientIt = m_clients.find(targetSocket);
    auto orderIt = m_replyOrder.find(targetSocket);
    if (clientIt == m_clients.end() || orderIt == m_replyOrder.end()) {
        return false;
    }
    const QByteArray frame = encodeEvent(eventPayload);
    const qsizetype currentQueued = targetSocket->bytesToWrite() + orderIt->readyBytes;
    if (currentQueued + frame.size() > m_limits.maxOutboundBytes) {
        return false;
    }
    if (!targetSocket->writeAndFlush(frame)) {
        scheduleClientDisconnect(targetSocket);
        return false;
    }
    const qsizetype queuedAfter = targetSocket->bytesToWrite() + orderIt->readyBytes;
    clientIt->peakOutboundBytes = std::max(clientIt->peakOutboundBytes, queuedAfter);
    return true;
}

void IpcServer::tryFlushRebaseNotice(ClientConnection *socket)
{
    auto clientIt = m_clients.find(socket);
    auto orderIt = m_replyOrder.find(socket);
    if (clientIt == m_clients.end() || orderIt == m_replyOrder.end()) {
        return;
    }
    ClientSession &client = clientIt.value();
    if (!client.rebaseRequired || !client.rebaseNoticePending || !socket->isConnected()) {
        return;
    }
    const QByteArray notice = encodeEvent({
        {QStringLiteral("type"), QStringLiteral("rebase-required")},
        {QStringLiteral("acknowledged_revision"), static_cast<qint64>(client.acknowledgedRevision)},
        {QStringLiteral("current_revision"), static_cast<qint64>(std::max(client.lastOfferedRevision, client.latestSkippedRevision))},
        {QStringLiteral("dropped_deltas"), static_cast<qint64>(client.droppedDeltas)},
    });
    const qsizetype currentQueued = socket->bytesToWrite() + orderIt->readyBytes;
    if (currentQueued + notice.size() <= m_limits.maxOutboundBytes) {
        if (!socket->writeAndFlush(notice)) {
            scheduleClientDisconnect(socket);
            return;
        }
        const qsizetype queuedAfter = socket->bytesToWrite() + orderIt->readyBytes;
        client.peakOutboundBytes = std::max(client.peakOutboundBytes, queuedAfter);
        client.rebaseNoticePending = false;
    }
}

void IpcServer::registerExternalPin(ExternalPin pin)
{
    if (pin.pinId.isEmpty()) {
        return;
    }
    m_externalPins.insert(pin.pinId, std::move(pin));
}

void IpcServer::releaseExternalPin(const QString &pinId)
{
    m_externalPins.remove(pinId);
}

QVector<IpcServer::ExternalPin> IpcServer::externalPins() const
{
    return m_externalPins.values().toVector();
}

QJsonObject IpcServer::diagnosticsJson(quint64 currentRuntimeRevision) const
{
    QJsonArray clientsArray;
    int slowClients = 0;
    int subscribedClients = 0;
    quint64 minAckRevision = std::numeric_limits<quint64>::max();

    for (auto it = m_clients.constBegin(); it != m_clients.constEnd(); ++it) {
        ClientConnection *socket = it.key();
        const ClientSession &client = it.value();
        const auto orderIt = m_replyOrder.constFind(socket);
        const qsizetype readyBytes = orderIt != m_replyOrder.cend() ? orderIt->readyBytes : 0;
        const int pendingDeferred = orderIt != m_replyOrder.cend() ? orderIt->pendingDeferred : 0;
        const qsizetype outboundQueued = (socket ? socket->bytesToWrite() : 0) + readyBytes;
        const bool isSlow = client.rebaseRequired || outboundQueued >= (m_limits.maxOutboundBytes / 2);
        if (isSlow) {
            ++slowClients;
        }
        if (client.subscribed) {
            ++subscribedClients;
            minAckRevision = std::min(minAckRevision, client.acknowledgedRevision);
        }
        clientsArray.append(QJsonObject{
            {QStringLiteral("client_id"), client.clientId},
            {QStringLiteral("actor_id"), client.actorId},
            {QStringLiteral("tier"), muzaiten::accessTierName(client.capabilities.tier)},
            {QStringLiteral("subscribed"), client.subscribed},
            {QStringLiteral("acknowledged_revision"), static_cast<qint64>(client.acknowledgedRevision)},
            {QStringLiteral("last_offered_revision"), static_cast<qint64>(client.lastOfferedRevision)},
            {QStringLiteral("outbound_queued_bytes"), static_cast<qint64>(outboundQueued)},
            {QStringLiteral("peak_outbound_bytes"), static_cast<qint64>(std::max(client.peakOutboundBytes, outboundQueued))},
            {QStringLiteral("pending_deferred_replies"), pendingDeferred},
            {QStringLiteral("unacked_deltas"), client.unackedDeltas},
            {QStringLiteral("rebase_required"), client.rebaseRequired},
            {QStringLiteral("dropped_deltas"), static_cast<qint64>(client.droppedDeltas)},
            {QStringLiteral("rebase_transitions"), static_cast<qint64>(client.rebaseTransitions)},
        });
    }

    QJsonArray pinsArray;
    for (auto it = m_externalPins.constBegin(); it != m_externalPins.constEnd(); ++it) {
        const ExternalPin &pin = it.value();
        pinsArray.append(QJsonObject{
            {QStringLiteral("pin_id"), pin.pinId},
            {QStringLiteral("owner"), pin.owner},
            {QStringLiteral("reason"), pin.reason},
            {QStringLiteral("base_generation"), pin.baseGeneration},
            {QStringLiteral("bytes_held"), pin.bytesHeld},
            {QStringLiteral("reclaimable"), pin.reclaimable},
        });
    }

    QJsonObject out{
        {QStringLiteral("limits"), QJsonObject{
            {QStringLiteral("max_request_bytes"), static_cast<qint64>(m_limits.maxRequestBytes)},
            {QStringLiteral("max_outbound_bytes"), static_cast<qint64>(m_limits.maxOutboundBytes)},
            {QStringLiteral("max_ready_reply_bytes"), static_cast<qint64>(m_limits.maxReadyReplyBytes)},
            {QStringLiteral("max_pending_deferred_replies"), m_limits.maxPendingDeferredReplies},
            {QStringLiteral("max_pending_artwork_deferred_replies"), effectiveArtworkDeferredLimit()},
            {QStringLiteral("max_delta_backlog"), m_limits.maxDeltaBacklog},
        }},
        {QStringLiteral("connected_clients"), static_cast<int>(m_clients.size())},
        {QStringLiteral("subscribed_clients"), subscribedClients},
        {QStringLiteral("slow_clients"), slowClients},
        {QStringLiteral("current_revision"), static_cast<qint64>(currentRuntimeRevision)},
        {QStringLiteral("min_acknowledged_revision"),
         subscribedClients > 0 ? QJsonValue(static_cast<qint64>(minAckRevision)) : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("total_dropped_deltas"), static_cast<qint64>(m_stats.totalDroppedDeltas)},
        {QStringLiteral("total_rebase_transitions"), static_cast<qint64>(m_stats.totalRebaseTransitions)},
        {QStringLiteral("evicted_slow_clients"), static_cast<qint64>(m_stats.evictedSlowClients)},
        {QStringLiteral("refused_deferred_replies"), static_cast<qint64>(m_stats.refusedDeferredReplies)},
        {QStringLiteral("clients"), clientsArray},
        {QStringLiteral("external_pins"), pinsArray},
    };
    if (!m_stats.lastEvictedClientId.isEmpty()) {
        out.insert(QStringLiteral("last_evicted_client_id"), m_stats.lastEvictedClientId);
        out.insert(QStringLiteral("last_eviction_reason"), m_stats.lastEvictionReason);
    }
    return m_redactor != nullptr ? m_redactor->redactJson(out) : out;
}

void IpcServer::evictSlowClient(ClientConnection *socket, const QString &reason)
{
    const auto clientIt = m_clients.find(socket);
    const quint64 connId = clientIt != m_clients.end() ? clientIt->connectionId : 0;
    const QString clientId = clientIt != m_clients.end() ? clientIt->clientId : QStringLiteral("unknown");
    ++m_stats.evictedSlowClients;
    m_stats.lastEvictedClientId = clientId;
    m_stats.lastEvictionReason = reason;

    if (connId != 0) {
        m_byConnId.remove(connId);
    }
    m_buffers.remove(socket);
    m_clients.remove(socket);
    const ReplyOrder dropped = m_replyOrder.take(socket);
    auto owned = m_ownedClients.take(socket);
    if (socket != nullptr) {
        socket->abortNow();
    }
    if (owned && m_loop != nullptr) {
        m_loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
    }
    for (const DisconnectHandler &onDisconnect : dropped.disconnectHandlers) {
        if (onDisconnect) {
            onDisconnect();
        }
    }
    if (connId != 0) {
        clientDisconnected(connId);
    }
}

void IpcServer::scheduleClientDisconnect(ClientConnection *socket)
{
    if (socket == nullptr || socket->disconnectScheduled) {
        return;
    }
    socket->disconnectScheduled = true;
    socket->disableNotifiers();
    if (m_loop == nullptr) {
        return;
    }
    m_loop->post([this, serverAlive = m_alive.token(), socket, socketAlive = socket->alive.token()]() {
        if (serverAlive && socketAlive && m_clients.contains(socket)) {
            onClientDisconnected(socket);
        }
    });
}

bool IpcServer::writeOutboundChunk(ClientConnection *socket, const QByteArray &chunk)
{
    const auto guard = socket->alive.token();
    // Admit the next reply whenever the outbound socket buffer has no backlog
    // that would push unread queued bytes over the cap; a single legitimate
    // large reply on a healthy empty socket is allowed.
    const qsizetype priorBytes = socket->bytesToWrite();
    if (priorBytes > m_limits.maxOutboundBytes
        || (priorBytes > 0 && priorBytes + chunk.size() > m_limits.maxOutboundBytes)) {
        evictSlowClient(socket, QStringLiteral("outbound-buffer-exceeded"));
        return false;
    }
    if (!socket->writeAndFlush(chunk)) {
        scheduleClientDisconnect(socket);
        return false;
    }
    if (!guard || !m_replyOrder.contains(socket)) {
        return false;
    }
    return true;
}

void IpcServer::answerMultiplexed(ClientConnection *socket, quint64 request, const QByteArray &reply)
{
    auto order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end() || !order->inFlightMultiplexed.remove(request)) {
        return;
    }
    if (order->deferredRequests.remove(request)) {
        order->pendingDeferred = std::max(0, order->pendingDeferred - 1);
    }
    if (order->artworkDeferredRequests.remove(request)) {
        order->pendingArtworkDeferred = std::max(0, order->pendingArtworkDeferred - 1);
    }
    order->disconnectHandlers.remove(request);

    if (!writeOutboundChunk(socket, reply)) {
        return;
    }
    order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end()) {
        return;
    }
    if (auto clientIt = m_clients.find(socket); clientIt != m_clients.end()) {
        const qsizetype queuedAfter = socket->bytesToWrite() + order->readyBytes;
        clientIt->peakOutboundBytes = std::max(clientIt->peakOutboundBytes, queuedAfter);
    }
}

void IpcServer::answer(ClientConnection *socket, quint64 request, quint64 fifoSeq, const QByteArray &reply)
{
    auto order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end() || fifoSeq < order->nextReply || order->ready.contains(fifoSeq)) {
        return;
    }
    if (order->deferredRequests.remove(request)) {
        order->pendingDeferred = std::max(0, order->pendingDeferred - 1);
    }
    if (order->artworkDeferredRequests.remove(request)) {
        order->pendingArtworkDeferred = std::max(0, order->pendingArtworkDeferred - 1);
    }
    order->disconnectHandlers.remove(request);

    bool wrote = false;
    if (fifoSeq == order->nextReply) {
        ++order->nextReply;
        if (!writeOutboundChunk(socket, reply)) {
            return;
        }
        wrote = true;
        order = m_replyOrder.find(socket);
        if (order == m_replyOrder.end()) {
            return;
        }
    } else {
        // Enforce maxReadyReplyBytes strictly on out-of-order replies held
        // behind an earlier pending deferred request.
        if (order->readyBytes + reply.size() > m_limits.maxReadyReplyBytes) {
            evictSlowClient(socket, QStringLiteral("ready-reply-buffer-exceeded"));
            return;
        }
        order->ready.insert(fifoSeq, reply);
        order->readyBytes += reply.size();
    }

    while (order->ready.contains(order->nextReply)) {
        const QByteArray chunk = order->ready.take(order->nextReply);
        order->readyBytes = std::max<qsizetype>(0, order->readyBytes - chunk.size());
        ++order->nextReply;

        if (!writeOutboundChunk(socket, chunk)) {
            return;
        }
        wrote = true;
        order = m_replyOrder.find(socket);
        if (order == m_replyOrder.end()) {
            return;
        }
    }
    if (wrote) {
        if (auto clientIt = m_clients.find(socket); clientIt != m_clients.end()) {
            const qsizetype queuedAfter = socket->bytesToWrite() + order->readyBytes;
            clientIt->peakOutboundBytes = std::max(clientIt->peakOutboundBytes, queuedAfter);
        }
    }
}

bool IpcServer::listen(QString path, QString lockPath)
{
    QString socketError;
    if (!IpcSocket::ensureSocketDirectory(path, &socketError)) {
        m_lastError = socketError;
        return false;
    }
    if (lockPath.isEmpty()) lockPath = path + QStringLiteral(".lock");
    auto lock = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(lockPath.toStdString()));
    // Keep the default stale lock time so dead-PID locks on this host
    // recover immediately, live owners are refused, and aged incomplete
    // lockfiles (for example a 0-byte file left by a crash before PID write)
    // still recover.
    if (!lock->tryLock()) {
        m_lastError = QStringLiteral("another muzaiten instance already owns %1").arg(lockPath);
        return false;
    }

    if (m_acceptWatched && m_server.fd() >= 0 && m_loop != nullptr) {
        m_loop->removeFd(m_server.fd());
        m_acceptWatched = false;
    }
    m_server.close();

    // A leftover socket file from an unclean shutdown would make listen() fail
    // forever. Only unlink it after taking the per-state lock; unlinking can
    // remove a live Unix socket, so it must not race another starter.
    const QByteArray encodedPath = path.toUtf8();
    const std::string_view pathView(encodedPath.constData(), static_cast<size_t>(encodedPath.size()));
    muzaiten::native::UnixServerSocket::removeSocketFile(pathView);
    if (!m_server.listen(pathView, /*userOnly=*/true)) {
        m_lastError = QString::fromStdString(m_server.lastErrorString());
        lock->unlock();
        return false;
    }

    m_acceptWatched = m_loop->addFd(m_server.fd(), EPOLLIN, [this, alive = m_alive.token()](uint32_t) {
        if (alive) {
            onNewConnection();
        }
    });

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
    for (;;) {
        const int clientFd = m_server.acceptNonBlocking();
        if (clientFd < 0) {
            break;
        }
        auto owned = std::make_shared<ClientConnection>(clientFd, m_loop);
        ClientConnection *socket = owned.get();
        m_ownedClients.insert(socket, std::move(owned));
        m_buffers.insert(socket, {});
        m_replyOrder.insert(socket, {});
        ClientSession session;
        session.connectionId = ++m_nextConnId;
        session.clientId = QStringLiteral("conn-%1").arg(session.connectionId);
        session.capabilities = m_defaultCapabilities;
        m_byConnId.insert(session.connectionId, socket);
        m_clients.insert(socket, std::move(session));

        socket->fdWatched = m_loop->addFd(
            clientFd, EPOLLIN,
            [this, serverAlive = m_alive.token(), socket, socketAlive = socket->alive.token()](uint32_t events) {
                if (!serverAlive || !socketAlive) {
                    return;
                }
                if ((events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0 && socket->readEnabled) {
                    onReadyRead(socket);
                }
                if (serverAlive && socketAlive && (events & EPOLLOUT) != 0 && socket->writeEnabled) {
                    onWriteReady(socket);
                }
            });
    }
}

void IpcServer::onWriteReady(ClientConnection *socket)
{
    if (!m_clients.contains(socket) || socket == nullptr) {
        return;
    }
    bool wroteAny = false;
    const bool ok = socket->flushOutbound(&wroteAny);
    if (!ok) {
        onClientDisconnected(socket);
        return;
    }
    if (socket->closeAfterWrite && socket->bytesToWrite() == 0) {
        onClientDisconnected(socket);
        return;
    }
    if (wroteAny) {
        onBytesWritten(socket);
    }
}

void IpcServer::onBytesWritten(ClientConnection *socket)
{
    tryFlushRebaseNotice(socket);
    const auto clientIt = m_clients.constFind(socket);
    if (clientIt != m_clients.cend() && socket != nullptr && socket->isConnected()) {
        clientOutboundDrained(clientIt->connectionId);
    }
}

void IpcServer::onClientDisconnected(ClientConnection *socket)
{
    if (socket == nullptr || !m_clients.contains(socket)) {
        return;
    }
    const auto clientIt = m_clients.constFind(socket);
    const quint64 connId = clientIt != m_clients.cend() ? clientIt->connectionId : 0;
    if (connId != 0) {
        m_byConnId.remove(connId);
    }
    m_buffers.remove(socket);
    m_clients.remove(socket);
    const ReplyOrder dropped = m_replyOrder.take(socket);
    auto owned = m_ownedClients.take(socket);
    socket->abortNow();
    if (owned && m_loop != nullptr) {
        m_loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
    }
    for (const DisconnectHandler &onDisconnect : dropped.disconnectHandlers) {
        if (onDisconnect) {
            onDisconnect();
        }
    }
    if (connId != 0) {
        clientDisconnected(connId);
    }
}

void IpcServer::onReadyRead(ClientConnection *socket)
{
    if (socket == nullptr || !m_buffers.contains(socket) || !socket->isConnected()) {
        return;
    }

    bool peerClosed = false;
    bool readError = false;
    const qsizetype maxReadBudget = m_limits.maxRequestBytes + 1;
    char chunk[16384];
    while (m_buffers.contains(socket) && m_buffers[socket].size() <= maxReadBudget) {
        const ssize_t n = ::recv(socket->fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            m_buffers[socket].append(chunk, static_cast<qsizetype>(n));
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
        readError = true;
        break;
    }

    // A handler may pump the event loop (e.g. "raise" builds the window), during
    // which the client can disconnect; the disconnect path removes this socket
    // from m_buffers and defers its destruction. Never hold a reference into
    // m_buffers across a handler call, and re-validate the socket after each one.
    const auto guard = socket->alive.token();
    const auto serverGuard = m_alive.token();
    qsizetype newline = -1;
    while (serverGuard && guard && m_buffers.contains(socket) && (newline = m_buffers[socket].indexOf('\n')) >= 0) {
        if (newline > m_limits.maxRequestBytes) {
            const QByteArray errReply = encodeReply(
                errorPayload(QStringLiteral("request too large"), QStringLiteral("request-too-large")));
            m_buffers.remove(socket);
            if (!socket->writeAndFlush(errReply) || socket->bytesToWrite() == 0) {
                onClientDisconnected(socket);
            } else {
                socket->closeAfterWrite = true;
                socket->setReadEnabled(false);
            }
            return;
        }
        const QByteArray line = m_buffers[socket].left(newline).trimmed();
        m_buffers[socket].remove(0, newline + 1);
        if (line.isEmpty()) {
            continue;
        }
        HandlerCall call;
        call.socket = socket;
        call.request = m_replyOrder[socket].nextRequest++;
        call.context.requestSeq = call.request;
        if (const auto clientIt = m_clients.constFind(socket); clientIt != m_clients.cend()) {
            call.context.connectionId = clientIt->connectionId;
            call.context.clientId = clientIt->clientId;
            call.context.actorId = clientIt->actorId;
            call.context.capabilities = clientIt->capabilities;
            call.context.requireGeneration = clientIt->requireGeneration;
        }

        HandlerCall *const outerCall = std::exchange(m_handlerCall, &call);
        const QByteArray reply = replyFor(socket, line);
        if (!serverGuard) {
            return;
        }
        m_handlerCall = outerCall;
        if (!guard || !m_replyOrder.contains(socket)) {
            return; // the client went away or was evicted while the handler ran
        }
        if (call.deferralRefused) {
            const QByteArray backpressure = encodeReply(
                errorPayload(QStringLiteral("Too many pending deferred replies on this connection"),
                             QStringLiteral("client-backpressure")),
                call.context.hasRequestId, call.context.requestId);
            if (call.context.hasRequestId) {
                answerMultiplexed(socket, call.request, backpressure);
            } else {
                answer(socket, call.request, call.fifoSeq, backpressure);
            }
        } else if (!call.deferred) {
            if (call.context.hasRequestId) {
                answerMultiplexed(socket, call.request, reply);
            } else {
                answer(socket, call.request, call.fifoSeq, reply);
            }
        }
    }

    if (serverGuard && guard && m_buffers.contains(socket) && m_buffers[socket].size() > m_limits.maxRequestBytes) {
        const QByteArray errReply = encodeReply(
            errorPayload(QStringLiteral("request too large"), QStringLiteral("request-too-large")));
        m_buffers.remove(socket);
        if (!socket->writeAndFlush(errReply) || socket->bytesToWrite() == 0) {
            onClientDisconnected(socket);
        } else {
            socket->closeAfterWrite = true;
            socket->setReadEnabled(false);
        }
        return;
    }

    if (serverGuard && guard && m_clients.contains(socket) && (peerClosed || readError)) {
        if (peerClosed && socket->bytesToWrite() > 0 && socket->isConnected()) {
            socket->closeAfterWrite = true;
            socket->setReadEnabled(false);
        } else {
            onClientDisconnected(socket);
        }
    }
}

QByteArray IpcServer::replyFor(ClientConnection *socket, const QByteArray &line)
{
    const auto assignOrderSlot = [this, socket]() {
        if (m_handlerCall == nullptr || m_handlerCall->socket != socket) {
            return;
        }
        auto orderIt = m_replyOrder.find(socket);
        if (orderIt == m_replyOrder.end()) {
            return;
        }
        if (m_handlerCall->context.hasRequestId) {
            orderIt->inFlightMultiplexed.insert(m_handlerCall->request);
        } else if (!m_handlerCall->hasFifoSeq) {
            m_handlerCall->fifoSeq = orderIt->nextFifoSeq++;
            m_handlerCall->hasFifoSeq = true;
        }
    };
    const auto encodeCurrent = [this](QJsonObject payload) {
        if (m_handlerCall != nullptr && m_handlerCall->context.hasRequestId) {
            return encodeReply(std::move(payload), true, m_handlerCall->context.requestId);
        }
        return encodeReply(std::move(payload));
    };

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        assignOrderSlot();
        return encodeCurrent(errorPayload(QStringLiteral("invalid request: expected a JSON object per line")));
    }
    const QJsonObject request = doc.object();
    if (m_handlerCall != nullptr && m_handlerCall->socket == socket && request.contains(QStringLiteral("request_id"))) {
        const QJsonValue rawId = request.value(QStringLiteral("request_id"));
        if (rawId.isDouble()) {
            const qint64 intId = rawId.toInteger(0);
            if (intId > 0) {
                m_handlerCall->context.hasRequestId = true;
                m_handlerCall->context.requestId = QJsonValue(intId);
            }
        } else if (rawId.isString()) {
            const QString strId = rawId.toString();
            if (!strId.isEmpty()) {
                m_handlerCall->context.hasRequestId = true;
                m_handlerCall->context.requestId = rawId;
            }
        }
    }
    assignOrderSlot();

    const QString command = request.value(QStringLiteral("command")).toString();
    if (command.isEmpty()) {
        return encodeCurrent(errorPayload(QStringLiteral("missing \"command\"")));
    }
    if (!m_handler) {
        return encodeCurrent(errorPayload(QStringLiteral("server not ready")));
    }

    const QJsonObject args = request.value(QStringLiteral("args")).toObject();
    if (m_handlerCall != nullptr && m_handlerCall->socket == socket) {
        auto &ctx = m_handlerCall->context;
        const QString reqClientId = envelopeValue(request, args, QStringLiteral("client_id")).toString().trimmed();
        if (!reqClientId.isEmpty()) {
            ctx.clientId = reqClientId;
        }
        const QString reqActorId = envelopeValue(request, args, QStringLiteral("actor_id")).toString().trimmed();
        if (!reqActorId.isEmpty()) {
            ctx.actorId = reqActorId;
        } else if (ctx.actorId.isEmpty() && !reqClientId.isEmpty()) {
            ctx.actorId = reqClientId;
        }
        ctx.hasStoreGeneration = hasEnvelopeKey(request, args, QStringLiteral("store_generation"));
        if (ctx.hasStoreGeneration) {
            ctx.storeGeneration = envelopeValue(request, args, QStringLiteral("store_generation")).toString();
        }
        if (hasEnvelopeKey(request, args, QStringLiteral("incarnation"))) {
            const qint64 inc = envelopeValue(request, args, QStringLiteral("incarnation")).toInteger(0);
            if (inc > 0) {
                ctx.incarnation = static_cast<quint64>(inc);
            }
        }
        if (hasEnvelopeKey(request, args, QStringLiteral("command_id"))) {
            const qint64 cmdId = envelopeValue(request, args, QStringLiteral("command_id")).toInteger(0);
            if (cmdId > 0) {
                ctx.commandId = static_cast<quint64>(cmdId);
            }
        }
        if (hasEnvelopeKey(request, args, QStringLiteral("not_after_ms"))) {
            const QJsonValue notAfterVal = envelopeValue(request, args, QStringLiteral("not_after_ms"));
            if (notAfterVal.isDouble()) {
                ctx.notAfterMs = static_cast<qint64>(notAfterVal.toDouble());
            }
        }
        ctx.canonicalPayloadHash = computeCanonicalPayloadHash(command, args);

        // Per-request access tier downgrade (non-escalation enforced; `hello` handles
        // persistent connection narrowing in its own handler). Only inspect top-level
        // request envelope keys so command arguments named "tier" (such as artwork
        // pixel tier in debug-telemetry-explain-artwork) are never intercepted.
        const bool hasAccessTier = request.contains(QStringLiteral("access_tier"));
        const bool hasTierOverride = hasAccessTier || request.contains(QStringLiteral("tier"));
        if (hasTierOverride && command != QLatin1String("hello")) {
            const QString tierText = hasAccessTier
                ? request.value(QStringLiteral("access_tier")).toString()
                : request.value(QStringLiteral("tier")).toString();
            const auto parsedTier = muzaiten::parseAccessTier(tierText);
            if (!parsedTier.has_value()) {
                return encodeCurrent(errorPayload(QStringLiteral("Unknown access tier"), QStringLiteral("invalid-tier")));
            }
            std::optional<bool> interactiveOpt;
            if (request.contains(QStringLiteral("interactive"))) {
                interactiveOpt = request.value(QStringLiteral("interactive")).toBool();
            }
            const auto requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsedTier, interactiveOpt);
            if (!ctx.capabilities.canNarrowTo(requestedCaps)) {
                return encodeCurrent(errorPayload(QStringLiteral("Request cannot escalate beyond connection access tier"),
                                                  QStringLiteral("unauthorized-tier")));
            }
            ctx.capabilities = ctx.capabilities.narrowTo(requestedCaps);
        }
    }
    return encodeCurrent(m_handler(command, args));
}
