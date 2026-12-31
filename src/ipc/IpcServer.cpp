#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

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

    std::size_t bytesToWrite() const noexcept
    {
        return outbound.size() - outboundOffset;
    }

    bool isConnected() const noexcept
    {
        return connected && fd >= 0;
    }

    void updateWatch() noexcept
    {
        if (fd < 0 || loop == nullptr) {
            return;
        }
        const std::uint32_t events = (connected && readEnabled ? static_cast<std::uint32_t>(EPOLLIN) : 0u)
            | (connected && writeEnabled ? static_cast<std::uint32_t>(EPOLLOUT) : 0u);
        // A client that only waits for its last replies stays watched for
        // EPOLLHUP, which epoll reports without being asked.
        if (events == 0u && !(connected && closeAfterWrite)) {
            if (fdWatched) {
                loop->removeFd(fd);
                fdWatched = false;
            }
        } else if (fdWatched) {
            loop->updateFd(fd, events);
        } else if (onEvents) {
            fdWatched = loop->addFd(fd, events, onEvents);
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
            const std::size_t remaining = outbound.size() - outboundOffset;
            const ssize_t n = ::send(fd, outbound.data() + outboundOffset, remaining, MSG_NOSIGNAL);
            if (n > 0) {
                outboundOffset += static_cast<std::size_t>(n);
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
                outbound.erase(0, outboundOffset);
                outboundOffset = 0;
            }
            setWriteEnabled(true);
        }
        return true;
    }

    bool writeAndFlush(std::string_view chunk)
    {
        if (!isConnected()) {
            return false;
        }
        if (chunk.empty()) {
            return true;
        }
        if (outbound.empty()) {
            std::size_t sent = 0;
            while (sent < chunk.size()) {
                const ssize_t n = ::send(fd, chunk.data() + sent, chunk.size() - sent, MSG_NOSIGNAL);
                if (n > 0) {
                    sent += static_cast<std::size_t>(n);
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
                outbound.append(chunk.data() + sent, chunk.size() - sent);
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
        onEvents = {};
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        outbound.clear();
        outboundOffset = 0;
    }

    int fd = -1;
    muzaiten::native::EventLoop *loop = nullptr;
    std::function<void(std::uint32_t)> onEvents;
    muzaiten::native::AliveGuard alive;
    bool fdWatched = false;
    bool readEnabled = true;
    bool writeEnabled = false;
    std::string outbound;
    std::size_t outboundOffset = 0;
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
std::unordered_set<std::string> profileOwners;
std::unordered_set<std::string> desktopOwners;

using muzaiten::native::Json;

Json errorPayload(std::string_view message, std::string_view code = {})
{
    Json out{{"error", std::string(message)}};
    if (!code.empty()) {
        out["code"] = std::string(code);
    }
    return out;
}

const Json &envelopeValue(const Json &request, const Json &args, std::string_view key)
{
    if (const Json *v = muzaiten::native::findField(request, key); v != nullptr) {
        return *v;
    }
    return muzaiten::native::getValue(args, key);
}

bool hasEnvelopeKey(const Json &request, const Json &args, std::string_view key)
{
    return muzaiten::native::findField(request, key) != nullptr
        || muzaiten::native::findField(args, key) != nullptr;
}

std::vector<std::uint8_t> computeCanonicalPayloadHash(std::string_view command, const Json &args)
{
    Json stripped = args.is_object() ? args : Json::object();
    static constexpr const char *envelopeKeys[]{
        "request_id",
        "actor_id",
        "client_id",
        "store_generation",
        "incarnation",
        "command_id",
        "not_after_ms",
        "access_tier",
    };
    for (const char *k : envelopeKeys) {
        stripped.erase(k);
    }
    muzaiten::native::Sha256Hasher hash;
    hash.update(command);
    hash.update(std::string_view("\x1f", 1));
    const std::string body = muzaiten::native::dumpJson(stripped);
    hash.update(std::string_view(body));
    const auto digest = hash.finalizeBytes();
    return std::vector<std::uint8_t>(digest.begin(), digest.end());
}

std::string verifyLastFmAuthUrl(std::string_view raw)
{
    constexpr std::string_view kPrefix = "https://www.last.fm/api/auth/?";
    if (!raw.starts_with(kPrefix)) {
        return {};
    }
    const std::string_view rest = raw.substr(kPrefix.size());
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
        for (std::size_t i = 0; i < sv.size(); ++i) {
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
    std::size_t pos = 0;
    std::size_t itemCount = 0;
    std::string decodedKey;
    std::string decodedVal;
    std::string rebuilt(kPrefix);
    while (pos <= rest.size()) {
        const std::size_t amp = rest.find('&', pos);
        const std::string_view part = (amp == std::string_view::npos)
            ? rest.substr(pos)
            : rest.substr(pos, amp - pos);
        if (!part.empty()) {
            const std::size_t eq = part.find('=');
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
    return rebuilt;
}

std::string stringValue(const Json &v)
{
    return v.is_string() ? v.get<std::string>() : std::string{};
}

std::int64_t int64Value(const Json &v, std::int64_t fallback = 0)
{
    if (v.is_number_integer()) return v.get<std::int64_t>();
    if (v.is_number_unsigned()) return static_cast<std::int64_t>(v.get<std::uint64_t>());
    if (v.is_number_float()) return static_cast<std::int64_t>(v.get<double>());
    return fallback;
}

} // namespace

IpcServer::ProfileLock::ProfileLock() = default;

IpcServer::ProfileLock::~ProfileLock()
{
    release();
}

bool IpcServer::ProfileLock::acquire(std::string_view stateDir)
{
    release();
    const std::string state(stateDir);
    const std::string lockPath = IpcSocket::lockPath(state);
    const std::lock_guard lock(ownerMutex);
    if (profileOwners.contains(state)) {
        m_lastError = "another muzaiten instance already owns " + lockPath;
        return false;
    }
    auto fileLock = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(lockPath));
    // A recorded process number can belong to a namesake, as in a container that
    // numbers its processes alike at every start.
    fileLock->setKernelOwnership();
    // The runtime and offline maintenance share an executable. Keep the role
    // on the locked inode even when the listener has closed during shutdown.
    if (!fileLock->tryLock("runtime")) {
        m_lastError = "another muzaiten instance already owns " + lockPath;
        return false;
    }
    m_lock = std::move(fileLock);
    m_stateDir = state;
    m_lastError.clear();
    profileOwners.insert(state);
    return true;
}

void IpcServer::ProfileLock::release()
{
    const std::lock_guard lock(ownerMutex);
    if (m_lock) {
        m_lock->unlock();
        m_lock.reset();
    }
    if (!m_stateDir.empty()) {
        profileOwners.erase(m_stateDir);
        m_stateDir.clear();
    }
}

IpcServer::IpcServer(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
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
    for (auto &[ptr, entry] : owned) {
        if (entry != nullptr) {
            entry->abortNow();
        }
    }
    owned.clear();

    const std::lock_guard lock(ownerMutex);
    m_server.close();
    if (!m_desktopState.empty()) profileOwners.erase(m_desktopState);
    if (!m_desktopRemoteState.empty()) desktopOwners.erase(m_desktopRemoteState);
    if (m_desktopLock) {
        m_desktopLock->unlock();
        m_desktopLock.reset();
    }
}

void IpcServer::setLimits(ClientLimits limits)
{
    limits.maxRequestBytes = std::max<std::size_t>(1024, limits.maxRequestBytes);
    limits.maxOutboundBytes = std::max<std::size_t>(1024, limits.maxOutboundBytes);
    limits.maxReadyReplyBytes = std::max<std::size_t>(1024, limits.maxReadyReplyBytes);
    limits.maxPendingDeferredReplies = std::max(1, limits.maxPendingDeferredReplies);
    if (limits.maxPendingArtworkDeferredReplies > 0) {
        limits.maxPendingArtworkDeferredReplies = std::min(limits.maxPendingArtworkDeferredReplies,
                                                           limits.maxPendingDeferredReplies);
    } else {
        limits.maxPendingArtworkDeferredReplies = 0;
    }
    limits.maxDeltaBacklog = std::max(1, limits.maxDeltaBacklog);
    limits.maxClients = std::max(1, limits.maxClients);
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

bool IpcServer::listenForDesktop(std::string_view stateDir)
{
    const std::string state(stateDir);
    const std::lock_guard lock(ownerMutex);
    if (profileOwners.contains(state)) {
        m_lastError = "another muzaiten instance already owns " + IpcSocket::lockPath(state);
        return false;
    }
    if (desktopOwners.contains(state)) {
        m_lastError = "another muzaiten desktop already owns " + IpcSocket::desktopLockPath(state);
        return false;
    }
    auto desktopLock = std::make_unique<muzaiten::native::LockFile>(
        std::filesystem::path(IpcSocket::desktopLockPath(state)));
    if (!desktopLock->tryLock()) {
        m_lastError = "another muzaiten desktop already owns " + IpcSocket::desktopLockPath(state);
        return false;
    }
    if (!listen(IpcSocket::controlPath(state), IpcSocket::lockPath(state))) {
        desktopLock->unlock();
        return false;
    }
    m_desktopLock = std::move(desktopLock);
    m_desktopState = state;
    m_desktopRemoteState = state;
    profileOwners.insert(state);
    desktopOwners.insert(state);
    return true;
}

bool IpcServer::listenForDesktopRemote(std::string_view stateDir)
{
    const std::string state(stateDir);
    const std::lock_guard lock(ownerMutex);
    if (desktopOwners.contains(state)) {
        m_lastError = "another muzaiten desktop already owns " + IpcSocket::desktopLockPath(state);
        return false;
    }
    if (!listen(IpcSocket::controlPath(state), IpcSocket::desktopLockPath(state))) {
        return false;
    }
    m_desktopRemoteState = state;
    desktopOwners.insert(state);
    return true;
}

bool IpcServer::listenForRuntime(std::string_view stateDir)
{
    const std::string state(stateDir);
    const std::lock_guard lock(ownerMutex);
    return listen(IpcSocket::serverPath(state),
                  profileOwners.contains(state) ? std::string{} : IpcSocket::lockPath(state));
}

void IpcServer::setHandler(Handler handler)
{
    m_handler = std::move(handler);
}

std::string IpcServer::encodeReply(Json payload, bool hasRequestId, const Json &requestId,
                                   bool preserveLastFmAuthUrl) const
{
    if (!payload.is_object()) {
        payload = Json::object();
    }
    std::string verifiedLastFmAuthUrl;
    if (preserveLastFmAuthUrl) {
        if (const Json *url = muzaiten::native::findField(payload, "url"); url != nullptr && url->is_string()) {
            verifiedLastFmAuthUrl = verifyLastFmAuthUrl(url->get_ref<const std::string &>());
        }
    }
    if (m_redactor != nullptr) {
        m_redactor->redactJsonInPlace(payload);
    }
    if (!verifiedLastFmAuthUrl.empty()) {
        payload["url"] = verifiedLastFmAuthUrl;
    }
    std::string error;
    if (auto it = payload.find("error"); it != payload.end()) {
        error = stringValue(*it);
        payload.erase(it);
    }
    payload["ok"] = error.empty();
    if (!error.empty()) {
        payload["error"] = error;
    }
    if (hasRequestId) {
        payload["request_id"] = requestId;
    }
    std::string out = muzaiten::native::dumpJson(payload);
    out.push_back('\n');
    return out;
}

std::string IpcServer::encodeEvent(Json payload) const
{
    if (!payload.is_object()) {
        payload = Json::object();
    }
    if (m_redactor != nullptr) {
        m_redactor->redactJsonInPlace(payload);
    }
    std::string out = muzaiten::native::dumpJson(payload);
    out.push_back('\n');
    return out;
}

int IpcServer::effectiveArtworkDeferredLimit() const
{
    if (m_limits.maxPendingArtworkDeferredReplies > 0) {
        return std::min(m_limits.maxPendingArtworkDeferredReplies, m_limits.maxPendingDeferredReplies);
    }
    return std::min(48, std::max(1, (m_limits.maxPendingDeferredReplies * 3) / 8));
}

bool IpcServer::testSetClientWatchFlags(std::uint64_t connId, bool readEnabled, bool writeEnabled)
{
    const auto it = m_byConnId.find(connId);
    if (it == m_byConnId.end() || it->second == nullptr) {
        return false;
    }
    it->second->setReadEnabled(readEnabled);
    it->second->setWriteEnabled(writeEnabled);
    return true;
}

bool IpcServer::testIsClientWatched(std::uint64_t connId) const
{
    const auto it = m_byConnId.find(connId);
    return it != m_byConnId.end() && it->second != nullptr && it->second->fdWatched;
}

IpcServer::Reply IpcServer::endWith(ReplyEnding ending, muzaiten::native::AliveToken serverAlive, Reply deliver)
{
    if (!ending) return deliver;
    return [ending = std::make_shared<ReplyEnding>(std::move(ending)), serverAlive = std::move(serverAlive),
            deliver = std::move(deliver)](Json payload) {
        if (!serverAlive) return;
        const auto end = std::exchange(*ending, {});
        if (!end) return; // already answered
        deliver(end(std::move(payload)));
    };
}

void IpcServer::setCurrentReplyEnding(ReplyEnding ending)
{
    if (m_handlerCall != nullptr) m_handlerCall->ending = std::move(ending);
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
    if (order->second.pendingDeferred >= m_limits.maxPendingDeferredReplies
        || (category == DeferCategory::BulkArtwork
            && order->second.pendingArtworkDeferred >= effectiveArtworkDeferredLimit())) {
        m_handlerCall->deferralRefused = true;
        ++m_stats.refusedDeferredReplies;
        return {};
    }
    m_handlerCall->deferred = true;
    ++order->second.pendingDeferred;
    order->second.deferredRequests.insert(m_handlerCall->request);
    if (category == DeferCategory::BulkArtwork) {
        ++order->second.pendingArtworkDeferred;
        order->second.artworkDeferredRequests.insert(m_handlerCall->request);
    }
    if (onDisconnect) {
        order->second.disconnectHandlers[m_handlerCall->request] = std::move(onDisconnect);
    }
    const bool isMultiplexed = m_handlerCall->context.hasRequestId;
    const Json requestId = m_handlerCall->context.requestId;
    const std::uint64_t fifoSeq = m_handlerCall->fifoSeq;
    return endWith(std::move(m_handlerCall->ending), m_alive.token(), [server = this, serverAlive = m_alive.token(),
            socket = m_handlerCall->socket, socketAlive = m_handlerCall->socket->alive.token(),
            request = m_handlerCall->request, fifoSeq, isMultiplexed, requestId](Json payload) {
        if (!serverAlive || !socketAlive) {
            return;
        }
        const std::string encoded = server->encodeReply(std::move(payload), isMultiplexed, requestId);
        if (isMultiplexed) {
            server->answerMultiplexed(socket, request, encoded);
        } else {
            server->answer(socket, request, fifoSeq, encoded);
        }
    });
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
    if (order->second.pendingDeferred >= m_limits.maxPendingDeferredReplies) {
        m_handlerCall->deferralRefused = true;
        ++m_stats.refusedDeferredReplies;
        return {};
    }
    m_handlerCall->deferred = true;
    ++order->second.pendingDeferred;
    order->second.deferredRequests.insert(m_handlerCall->request);
    if (onDisconnect) {
        order->second.disconnectHandlers[m_handlerCall->request] = std::move(onDisconnect);
    }
    const bool isMultiplexed = m_handlerCall->context.hasRequestId;
    const Json requestId = m_handlerCall->context.requestId;
    const std::uint64_t fifoSeq = m_handlerCall->fifoSeq;
    return endWith(std::move(m_handlerCall->ending), m_alive.token(), [server = this, serverAlive = m_alive.token(),
            socket = m_handlerCall->socket, socketAlive = m_handlerCall->socket->alive.token(),
            request = m_handlerCall->request, fifoSeq, isMultiplexed, requestId](Json payload) {
        if (!serverAlive || !socketAlive) {
            return;
        }
        const std::string encoded = server->encodeReply(std::move(payload), isMultiplexed, requestId, /*preserveLastFmAuthUrl=*/true);
        if (isMultiplexed) {
            server->answerMultiplexed(socket, request, encoded);
        } else {
            server->answer(socket, request, fifoSeq, encoded);
        }
    });
}

std::uint64_t IpcServer::requester() const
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

std::uint64_t IpcServer::currentIpcClientId() const
{
    return m_handlerCall ? m_handlerCall->context.connectionId : 0;
}

bool IpcServer::isRequesterConnected(std::uint64_t requester) const
{
    if (requester == 0) {
        return false;
    }
    const auto it = m_byConnId.find(requester);
    ClientConnection *socket = it != m_byConnId.end() ? it->second : nullptr;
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

bool IpcServer::configureCurrentClient(std::string_view clientId, std::string_view actorId,
                                       std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps,
                                       std::optional<bool> requireGeneration,
                                       std::string *errorCode, std::string *errorMessage)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        if (errorCode) *errorCode = "unavailable";
        if (errorMessage) *errorMessage = "No active IPC client connection";
        return false;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        if (errorCode) *errorCode = "unavailable";
        if (errorMessage) *errorMessage = "IPC client session not found";
        return false;
    }
    if (requestedCaps.has_value()) {
        if (!it->second.capabilities.canNarrowTo(*requestedCaps)) {
            if (errorCode) *errorCode = "unauthorized-tier";
            if (errorMessage) *errorMessage = "Cannot escalate connection access tier";
            return false;
        }
        it->second.capabilities = it->second.capabilities.narrowTo(*requestedCaps);
        m_handlerCall->context.capabilities = it->second.capabilities;
    }
    if (!clientId.empty()) {
        it->second.clientId = std::string(clientId);
        m_handlerCall->context.clientId = it->second.clientId;
        if (it->second.actorId.empty() && actorId.empty()) {
            it->second.actorId = it->second.clientId;
            m_handlerCall->context.actorId = it->second.clientId;
        }
    }
    if (!actorId.empty()) {
        it->second.actorId = std::string(actorId);
        m_handlerCall->context.actorId = it->second.actorId;
    }
    if (requireGeneration.has_value()) {
        it->second.requireGeneration = it->second.requireGeneration || *requireGeneration;
        m_handlerCall->context.requireGeneration = it->second.requireGeneration;
    }
    return true;
}

void IpcServer::setCurrentClientSubscribed(bool subscribed, const std::vector<std::string> &domains,
                                           std::uint64_t initialAckRevision)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        return;
    }
    it->second.subscribed = subscribed;
    it->second.subscribedDomains.clear();
    for (const std::string &domain : domains) {
        const std::string trimmed = muzaiten::native::toLowerAscii(muzaiten::native::trim(domain));
        if (!trimmed.empty()) {
            it->second.subscribedDomains.insert(trimmed);
        }
    }
    if (subscribed) {
        it->second.acknowledgedRevision = initialAckRevision;
        it->second.lastOfferedRevision = initialAckRevision;
        it->second.unackedDeltas = 0;
        it->second.rebaseRequired = false;
        it->second.rebaseNoticePending = false;
        clientReceives();
    }
}

bool IpcServer::hasReceiver(std::string_view domain) const
{
    const auto name = muzaiten::native::toLowerAscii(muzaiten::native::trim(domain));
    return std::ranges::any_of(m_clients, [&](const auto &entry) {
        const auto &[socket, client] = entry;
        return client.subscribed && !client.rebaseRequired && client.subscribedDomains.contains(name) && socket->isConnected();
    });
}

bool IpcServer::acknowledgeCurrentClientRevision(std::uint64_t revision, bool *rebaseRequiredOut,
                                                 std::uint64_t *droppedDeltasOut)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return false;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        return false;
    }
    if (revision > it->second.acknowledgedRevision) {
        it->second.acknowledgedRevision = revision;
    }
    if (!it->second.rebaseRequired && it->second.acknowledgedRevision >= it->second.lastOfferedRevision) {
        it->second.unackedDeltas = 0;
    } else if (!it->second.rebaseRequired && it->second.unackedDeltas > 0) {
        it->second.unackedDeltas = std::max(0, it->second.unackedDeltas - 1);
    }
    if (rebaseRequiredOut != nullptr) {
        *rebaseRequiredOut = it->second.rebaseRequired;
    }
    if (droppedDeltasOut != nullptr) {
        *droppedDeltasOut = it->second.droppedDeltas;
    }
    return true;
}

std::uint64_t IpcServer::clearCurrentClientRebase(std::uint64_t rebasedRevision)
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return 0;
    }
    auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end()) {
        return 0;
    }
    const std::uint64_t dropped = it->second.droppedDeltas;
    it->second.rebaseRequired = false;
    it->second.rebaseNoticePending = false;
    it->second.unackedDeltas = 0;
    it->second.acknowledgedRevision = std::max(it->second.acknowledgedRevision, rebasedRevision);
    it->second.lastOfferedRevision = std::max(it->second.lastOfferedRevision, rebasedRevision);
    it->second.latestSkippedRevision = 0;
    if (it->second.subscribed) clientReceives();
    return dropped;
}

bool IpcServer::isCurrentClientSubscribed(std::string_view domain) const
{
    if (m_handlerCall == nullptr || m_handlerCall->socket == nullptr) {
        return false;
    }
    const auto it = m_clients.find(m_handlerCall->socket);
    if (it == m_clients.end() || !it->second.subscribed) {
        return false;
    }
    if (domain.empty() || it->second.subscribedDomains.empty()) {
        return true;
    }
    return it->second.subscribedDomains.contains(muzaiten::native::toLowerAscii(domain));
}

bool IpcServer::publishEvent(std::string_view domain, std::uint64_t revision, Json eventPayload,
                             std::uint64_t onlyClientId)
{
    if (m_clients.empty()) {
        return false;
    }
    ClientConnection *targetSocket = nullptr;
    if (onlyClientId != 0) {
        const auto byIt = m_byConnId.find(onlyClientId);
        if (byIt == m_byConnId.end() || byIt->second == nullptr) {
            return false;
        }
        targetSocket = byIt->second;
    }

    const std::string normalizedDomain = muzaiten::native::toLowerAscii(muzaiten::native::trim(domain));

    std::vector<ClientConnection *> sockets;
    sockets.reserve(targetSocket != nullptr ? 1 : m_clients.size());
    bool anyNeedsFrame = false;
    if (targetSocket != nullptr) {
        if (const auto clientIt = m_clients.find(targetSocket); clientIt != m_clients.end()) {
            const ClientSession &client = clientIt->second;
            if (client.subscribed
                && (client.subscribedDomains.empty() || client.subscribedDomains.contains(normalizedDomain))
                && targetSocket->isConnected()) {
                sockets.push_back(targetSocket);
                if (!client.rebaseRequired) {
                    anyNeedsFrame = true;
                }
            }
        }
    } else {
        for (const auto &[sock, client] : m_clients) {
            if (!client.subscribed) {
                continue;
            }
            if (!client.subscribedDomains.empty() && !client.subscribedDomains.contains(normalizedDomain)) {
                continue;
            }
            if (!sock->isConnected()) {
                continue;
            }
            sockets.push_back(sock);
            if (!client.rebaseRequired) {
                anyNeedsFrame = true;
            }
        }
    }
    if (sockets.empty()) {
        return false;
    }

    std::string frame;
    if (anyNeedsFrame) {
        if (!eventPayload.is_object()) {
            eventPayload = Json::object();
        }
        if (!eventPayload.contains("domain")) {
            eventPayload["domain"] = normalizedDomain;
        }
        if (revision != 0 && !eventPayload.contains("revision")) {
            eventPayload["revision"] = static_cast<std::int64_t>(revision);
        }
        frame = encodeEvent(std::move(eventPayload));
    }

    bool given = false;
    for (ClientConnection *socket : sockets) {
        auto clientIt = m_clients.find(socket);
        auto orderIt = m_replyOrder.find(socket);
        if (clientIt == m_clients.end() || orderIt == m_replyOrder.end()) {
            continue;
        }
        ClientSession &client = clientIt->second;
        if (!client.subscribed || !socket->isConnected()) {
            continue;
        }
        if (client.rebaseRequired) {
            ++client.droppedDeltas;
            ++m_stats.totalDroppedDeltas;
            client.latestSkippedRevision = std::max(client.latestSkippedRevision, revision);
            continue;
        }
        const std::size_t currentQueued = socket->bytesToWrite() + orderIt->second.readyBytes;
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
        const std::size_t queuedAfter = socket->bytesToWrite() + orderIt->second.readyBytes;
        client.peakOutboundBytes = std::max(client.peakOutboundBytes, queuedAfter);
        client.lastOfferedRevision = std::max(client.lastOfferedRevision, revision);
        ++client.unackedDeltas;
        given = given || client.subscribedDomains.contains(normalizedDomain);
    }
    return given;
}

bool IpcServer::sendEventToClient(std::uint64_t clientId, Json eventPayload)
{
    if (clientId == 0 || m_clients.empty()) {
        return false;
    }
    const auto byIt = m_byConnId.find(clientId);
    ClientConnection *targetSocket = byIt != m_byConnId.end() ? byIt->second : nullptr;
    if (targetSocket == nullptr || !targetSocket->isConnected()) {
        return false;
    }
    auto clientIt = m_clients.find(targetSocket);
    auto orderIt = m_replyOrder.find(targetSocket);
    if (clientIt == m_clients.end() || orderIt == m_replyOrder.end()) {
        return false;
    }
    const std::string frame = encodeEvent(std::move(eventPayload));
    const std::size_t currentQueued = targetSocket->bytesToWrite() + orderIt->second.readyBytes;
    if (currentQueued + frame.size() > m_limits.maxOutboundBytes) {
        return false;
    }
    if (!targetSocket->writeAndFlush(frame)) {
        scheduleClientDisconnect(targetSocket);
        return false;
    }
    const std::size_t queuedAfter = targetSocket->bytesToWrite() + orderIt->second.readyBytes;
    clientIt->second.peakOutboundBytes = std::max(clientIt->second.peakOutboundBytes, queuedAfter);
    return true;
}

void IpcServer::tryFlushRebaseNotice(ClientConnection *socket)
{
    auto clientIt = m_clients.find(socket);
    auto orderIt = m_replyOrder.find(socket);
    if (clientIt == m_clients.end() || orderIt == m_replyOrder.end()) {
        return;
    }
    ClientSession &client = clientIt->second;
    if (!client.rebaseRequired || !client.rebaseNoticePending || !socket->isConnected()) {
        return;
    }
    const std::string notice = encodeEvent(Json{
        {"type", "rebase-required"},
        {"acknowledged_revision", static_cast<std::int64_t>(client.acknowledgedRevision)},
        {"current_revision", static_cast<std::int64_t>(std::max(client.lastOfferedRevision, client.latestSkippedRevision))},
        {"dropped_deltas", static_cast<std::int64_t>(client.droppedDeltas)},
    });
    const std::size_t currentQueued = socket->bytesToWrite() + orderIt->second.readyBytes;
    if (currentQueued + notice.size() <= m_limits.maxOutboundBytes) {
        if (!socket->writeAndFlush(notice)) {
            scheduleClientDisconnect(socket);
            return;
        }
        const std::size_t queuedAfter = socket->bytesToWrite() + orderIt->second.readyBytes;
        client.peakOutboundBytes = std::max(client.peakOutboundBytes, queuedAfter);
        client.rebaseNoticePending = false;
    }
}

void IpcServer::registerExternalPin(ExternalPin pin)
{
    if (pin.pinId.empty()) {
        return;
    }
    m_externalPins[pin.pinId] = std::move(pin);
}

void IpcServer::releaseExternalPin(std::string_view pinId)
{
    m_externalPins.erase(std::string(pinId));
}

std::vector<IpcServer::ExternalPin> IpcServer::externalPins() const
{
    std::vector<ExternalPin> out;
    out.reserve(m_externalPins.size());
    for (const auto &[_, pin] : m_externalPins) {
        out.push_back(pin);
    }
    return out;
}

Json IpcServer::diagnosticsJson(std::uint64_t currentRuntimeRevision) const
{
    Json clientsArray = Json::array();
    int slowClients = 0;
    int subscribedClients = 0;
    std::uint64_t minAckRevision = std::numeric_limits<std::uint64_t>::max();

    for (const auto &[socket, client] : m_clients) {
        const auto orderIt = m_replyOrder.find(socket);
        const std::size_t readyBytes = orderIt != m_replyOrder.end() ? orderIt->second.readyBytes : 0;
        const int pendingDeferred = orderIt != m_replyOrder.end() ? orderIt->second.pendingDeferred : 0;
        const std::size_t outboundQueued = (socket ? socket->bytesToWrite() : 0) + readyBytes;
        const bool isSlow = client.rebaseRequired || outboundQueued >= (m_limits.maxOutboundBytes / 2);
        if (isSlow) {
            ++slowClients;
        }
        if (client.subscribed) {
            ++subscribedClients;
            minAckRevision = std::min(minAckRevision, client.acknowledgedRevision);
        }
        clientsArray.push_back(Json{
            {"client_id", client.clientId},
            {"actor_id", client.actorId},
            {"tier", std::string(muzaiten::accessTierName(client.capabilities.tier))},
            {"subscribed", client.subscribed},
            {"acknowledged_revision", static_cast<std::int64_t>(client.acknowledgedRevision)},
            {"last_offered_revision", static_cast<std::int64_t>(client.lastOfferedRevision)},
            {"outbound_queued_bytes", static_cast<std::int64_t>(outboundQueued)},
            {"peak_outbound_bytes", static_cast<std::int64_t>(std::max(client.peakOutboundBytes, outboundQueued))},
            {"pending_deferred_replies", pendingDeferred},
            {"unacked_deltas", client.unackedDeltas},
            {"rebase_required", client.rebaseRequired},
            {"dropped_deltas", static_cast<std::int64_t>(client.droppedDeltas)},
            {"rebase_transitions", static_cast<std::int64_t>(client.rebaseTransitions)},
        });
    }

    Json pinsArray = Json::array();
    for (const auto &[_, pin] : m_externalPins) {
        pinsArray.push_back(Json{
            {"pin_id", pin.pinId},
            {"owner", pin.owner},
            {"reason", pin.reason},
            {"base_generation", pin.baseGeneration},
            {"bytes_held", pin.bytesHeld},
            {"reclaimable", pin.reclaimable},
        });
    }

    Json out{
        {"limits", Json{
            {"max_request_bytes", static_cast<std::int64_t>(m_limits.maxRequestBytes)},
            {"max_outbound_bytes", static_cast<std::int64_t>(m_limits.maxOutboundBytes)},
            {"max_ready_reply_bytes", static_cast<std::int64_t>(m_limits.maxReadyReplyBytes)},
            {"max_pending_deferred_replies", m_limits.maxPendingDeferredReplies},
            {"max_pending_artwork_deferred_replies", effectiveArtworkDeferredLimit()},
            {"max_delta_backlog", m_limits.maxDeltaBacklog},
            {"max_clients", m_limits.maxClients},
        }},
        {"connected_clients", static_cast<int>(m_clients.size())},
        {"subscribed_clients", subscribedClients},
        {"slow_clients", slowClients},
        {"current_revision", static_cast<std::int64_t>(currentRuntimeRevision)},
        {"min_acknowledged_revision",
         subscribedClients > 0 ? Json(static_cast<std::int64_t>(minAckRevision)) : Json(nullptr)},
        {"total_dropped_deltas", static_cast<std::int64_t>(m_stats.totalDroppedDeltas)},
        {"total_rebase_transitions", static_cast<std::int64_t>(m_stats.totalRebaseTransitions)},
        {"evicted_slow_clients", static_cast<std::int64_t>(m_stats.evictedSlowClients)},
        {"refused_deferred_replies", static_cast<std::int64_t>(m_stats.refusedDeferredReplies)},
        {"clients", std::move(clientsArray)},
        {"external_pins", std::move(pinsArray)},
    };
    if (!m_stats.lastEvictedClientId.empty()) {
        out["last_evicted_client_id"] = m_stats.lastEvictedClientId;
        out["last_eviction_reason"] = m_stats.lastEvictionReason;
    }
    if (m_redactor != nullptr) {
        m_redactor->redactJsonInPlace(out);
    }
    return out;
}

void IpcServer::evictSlowClient(ClientConnection *socket, std::string_view reason)
{
    const auto clientIt = m_clients.find(socket);
    const std::uint64_t connId = clientIt != m_clients.end() ? clientIt->second.connectionId : 0;
    const std::string clientId = clientIt != m_clients.end() ? clientIt->second.clientId : std::string("unknown");
    ++m_stats.evictedSlowClients;
    m_stats.lastEvictedClientId = clientId;
    m_stats.lastEvictionReason = std::string(reason);

    if (connId != 0) {
        m_byConnId.erase(connId);
    }
    m_buffers.erase(socket);
    m_clients.erase(socket);
    ReplyOrder dropped;
    if (auto ordIt = m_replyOrder.find(socket); ordIt != m_replyOrder.end()) {
        dropped = std::move(ordIt->second);
        m_replyOrder.erase(ordIt);
    }
    std::shared_ptr<ClientConnection> owned;
    if (auto ownIt = m_ownedClients.find(socket); ownIt != m_ownedClients.end()) {
        owned = std::move(ownIt->second);
        m_ownedClients.erase(ownIt);
    }
    if (socket != nullptr) {
        socket->abortNow();
    }
    if (owned && m_loop != nullptr) {
        m_loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
    }
    for (const auto &[_, onDisconnect] : dropped.disconnectHandlers) {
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

bool IpcServer::writeOutboundChunk(ClientConnection *socket, std::string_view chunk)
{
    const auto guard = socket->alive.token();
    // Admit the next reply whenever the outbound socket buffer has no backlog
    // that would push unread queued bytes over the cap; a single legitimate
    // large reply on a healthy empty socket is allowed.
    const std::size_t priorBytes = socket->bytesToWrite();
    if (priorBytes > m_limits.maxOutboundBytes
        || (priorBytes > 0 && priorBytes + chunk.size() > m_limits.maxOutboundBytes)) {
        evictSlowClient(socket, "outbound-buffer-exceeded");
        return false;
    }
    if (!socket->writeAndFlush(chunk)) {
        scheduleClientDisconnect(socket);
        return false;
    }
    if (!guard || !m_replyOrder.contains(socket)) {
        return false;
    }
    if (socket->closeAfterWrite && socket->bytesToWrite() == 0 && !awaitsReplies(socket)) {
        scheduleClientDisconnect(socket);
    }
    return true;
}

// Whether a reply to an earlier request of this client is still to come or held
// back behind one.
bool IpcServer::awaitsReplies(ClientConnection *socket) const
{
    const auto order = m_replyOrder.find(socket);
    return order != m_replyOrder.end()
        && (order->second.pendingDeferred > 0 || !order->second.ready.empty());
}

void IpcServer::answerMultiplexed(ClientConnection *socket, std::uint64_t request, std::string_view reply)
{
    auto order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end() || order->second.inFlightMultiplexed.erase(request) == 0) {
        return;
    }
    if (order->second.deferredRequests.erase(request) > 0) {
        order->second.pendingDeferred = std::max(0, order->second.pendingDeferred - 1);
    }
    if (order->second.artworkDeferredRequests.erase(request) > 0) {
        order->second.pendingArtworkDeferred = std::max(0, order->second.pendingArtworkDeferred - 1);
    }
    order->second.disconnectHandlers.erase(request);

    if (!writeOutboundChunk(socket, reply)) {
        return;
    }
    order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end()) {
        return;
    }
    if (auto clientIt = m_clients.find(socket); clientIt != m_clients.end()) {
        const std::size_t queuedAfter = socket->bytesToWrite() + order->second.readyBytes;
        clientIt->second.peakOutboundBytes = std::max(clientIt->second.peakOutboundBytes, queuedAfter);
    }
}

void IpcServer::answer(ClientConnection *socket, std::uint64_t request, std::uint64_t fifoSeq, std::string_view reply)
{
    auto order = m_replyOrder.find(socket);
    if (order == m_replyOrder.end() || fifoSeq < order->second.nextReply || order->second.ready.contains(fifoSeq)) {
        return;
    }
    if (order->second.deferredRequests.erase(request) > 0) {
        order->second.pendingDeferred = std::max(0, order->second.pendingDeferred - 1);
    }
    if (order->second.artworkDeferredRequests.erase(request) > 0) {
        order->second.pendingArtworkDeferred = std::max(0, order->second.pendingArtworkDeferred - 1);
    }
    order->second.disconnectHandlers.erase(request);

    bool wrote = false;
    if (fifoSeq == order->second.nextReply) {
        ++order->second.nextReply;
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
        if (order->second.readyBytes + reply.size() > m_limits.maxReadyReplyBytes) {
            evictSlowClient(socket, "ready-reply-buffer-exceeded");
            return;
        }
        order->second.ready.emplace(fifoSeq, std::string(reply));
        order->second.readyBytes += reply.size();
    }

    for (;;) {
        auto readyIt = order->second.ready.find(order->second.nextReply);
        if (readyIt == order->second.ready.end()) break;
        const std::string chunk = std::move(readyIt->second);
        order->second.ready.erase(readyIt);
        order->second.readyBytes = order->second.readyBytes >= chunk.size()
            ? order->second.readyBytes - chunk.size()
            : 0;
        ++order->second.nextReply;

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
            const std::size_t queuedAfter = socket->bytesToWrite() + order->second.readyBytes;
            clientIt->second.peakOutboundBytes = std::max(clientIt->second.peakOutboundBytes, queuedAfter);
        }
    }
}

bool IpcServer::listen(std::string path, std::string lockPath)
{
    std::string socketError;
    if (!IpcSocket::ensureSocketDirectory(path, &socketError)) {
        m_lastError = std::move(socketError);
        return false;
    }
    if (lockPath.empty()) lockPath = path + ".lock";
    auto lock = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(lockPath));
    // An owner killed before it wrote its record leaves an empty file, and a
    // recorded number can belong to a namesake. Only the held lock counts.
    lock->setKernelOwnership();
    if (!lock->tryLock()) {
        m_lastError = "another muzaiten instance already owns " + lockPath;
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
    muzaiten::native::UnixServerSocket::removeSocketFile(path);
    if (!m_server.listen(path, /*userOnly=*/true)) {
        m_lastError = m_server.lastErrorString();
        lock->unlock();
        return false;
    }

    watchListener();

    m_lock = std::move(lock);
    m_path = std::move(path);
    return true;
}

std::string IpcServer::serverPath() const
{
    return m_path;
}

std::string IpcServer::lastError() const
{
    return m_lastError;
}

void IpcServer::watchListener()
{
    m_acceptWatched = m_loop->addFd(m_server.fd(), EPOLLIN, [this, alive = m_alive.token()](std::uint32_t) {
        if (alive) {
            onNewConnection();
        }
    });
}

// A connection that cannot be accepted stays in the queue and keeps the listener
// readable. Watching on would call back at once, over and over, so the listener
// rests before the next attempt.
void IpcServer::pauseListener()
{
    if (!m_acceptWatched) {
        return;
    }
    m_loop->removeFd(m_server.fd());
    m_acceptWatched = false;
    m_loop->scheduleAfter(std::chrono::milliseconds(250), [this, alive = m_alive.token()]() {
        if (alive && !m_acceptWatched && m_server.fd() >= 0) {
            watchListener();
        }
    });
}

void IpcServer::onNewConnection()
{
    for (;;) {
        const int clientFd = m_server.acceptNonBlocking();
        if (clientFd < 0) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
                pauseListener();
            }
            break;
        }
        auto owned = std::make_shared<ClientConnection>(clientFd, m_loop);
        ClientConnection *socket = owned.get();
        if (m_clients.size() >= static_cast<std::size_t>(m_limits.maxClients)) {
            (void)socket->writeAndFlush(encodeReply(
                errorPayload("Too many programs are connected to muzaiten", "too-many-clients")));
            continue; // closes the connection
        }
        m_ownedClients.emplace(socket, std::move(owned));
        m_buffers.emplace(socket, std::string{});
        m_replyOrder.emplace(socket, ReplyOrder{});
        ClientSession session;
        session.connectionId = ++m_nextConnId;
        session.clientId = "conn-" + std::to_string(session.connectionId);
        session.capabilities = m_defaultCapabilities;
        m_byConnId.emplace(session.connectionId, socket);
        m_clients.emplace(socket, std::move(session));

        socket->onEvents =
            [this, serverAlive = m_alive.token(), socket, socketAlive = socket->alive.token()](std::uint32_t events) {
                if (!serverAlive || !socketAlive) {
                    return;
                }
                if ((events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0 && socket->readEnabled) {
                    onReadyRead(socket);
                } else if ((events & (EPOLLHUP | EPOLLERR)) != 0 && !socket->readEnabled) {
                    onClientDisconnected(socket);
                    return;
                }
                if (serverAlive && socketAlive && (events & EPOLLOUT) != 0 && socket->writeEnabled) {
                    onWriteReady(socket);
                }
            };
        socket->fdWatched = m_loop->addFd(clientFd, EPOLLIN, socket->onEvents);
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
    if (socket->closeAfterWrite && socket->bytesToWrite() == 0 && !awaitsReplies(socket)) {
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
    const auto clientIt = m_clients.find(socket);
    if (clientIt != m_clients.end() && socket != nullptr && socket->isConnected()) {
        clientOutboundDrained(clientIt->second.connectionId);
    }
}

void IpcServer::onClientDisconnected(ClientConnection *socket)
{
    if (socket == nullptr || !m_clients.contains(socket)) {
        return;
    }
    const auto clientIt = m_clients.find(socket);
    const std::uint64_t connId = clientIt != m_clients.end() ? clientIt->second.connectionId : 0;
    if (connId != 0) {
        m_byConnId.erase(connId);
    }
    m_buffers.erase(socket);
    m_clients.erase(socket);
    ReplyOrder dropped;
    if (auto ordIt = m_replyOrder.find(socket); ordIt != m_replyOrder.end()) {
        dropped = std::move(ordIt->second);
        m_replyOrder.erase(ordIt);
    }
    std::shared_ptr<ClientConnection> owned;
    if (auto ownIt = m_ownedClients.find(socket); ownIt != m_ownedClients.end()) {
        owned = std::move(ownIt->second);
        m_ownedClients.erase(ownIt);
    }
    socket->abortNow();
    if (owned && m_loop != nullptr) {
        m_loop->post([owned = std::move(owned)]() mutable { owned.reset(); });
    }
    for (const auto &[_, onDisconnect] : dropped.disconnectHandlers) {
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
    const std::size_t maxReadBudget = m_limits.maxRequestBytes + 1;
    char chunk[16384];
    while (m_buffers.contains(socket) && m_buffers[socket].size() <= maxReadBudget) {
        const ssize_t n = ::recv(socket->fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            m_buffers[socket].append(chunk, static_cast<std::size_t>(n));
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
    std::size_t newline = std::string::npos;
    while (serverGuard && guard && m_buffers.contains(socket)
           && (newline = m_buffers[socket].find('\n')) != std::string::npos) {
        if (newline > m_limits.maxRequestBytes) {
            const std::string errReply = encodeReply(errorPayload("request too large", "request-too-large"));
            m_buffers.erase(socket);
            if (!socket->writeAndFlush(errReply) || socket->bytesToWrite() == 0) {
                onClientDisconnected(socket);
            } else {
                socket->closeAfterWrite = true;
                socket->setReadEnabled(false);
            }
            return;
        }
        const std::string line(muzaiten::native::trim(std::string_view(m_buffers[socket]).substr(0, newline)));
        m_buffers[socket].erase(0, newline + 1);
        if (line.empty()) {
            continue;
        }
        HandlerCall call;
        call.socket = socket;
        call.request = m_replyOrder[socket].nextRequest++;
        call.context.requestSeq = call.request;
        if (const auto clientIt = m_clients.find(socket); clientIt != m_clients.end()) {
            call.context.connectionId = clientIt->second.connectionId;
            call.context.clientId = clientIt->second.clientId;
            call.context.actorId = clientIt->second.actorId;
            call.context.capabilities = clientIt->second.capabilities;
            call.context.requireGeneration = clientIt->second.requireGeneration;
        }

        HandlerCall *const outerCall = std::exchange(m_handlerCall, &call);
        const std::string reply = replyFor(socket, line);
        if (!serverGuard) {
            return;
        }
        m_handlerCall = outerCall;
        if (!guard || !m_replyOrder.contains(socket)) {
            return; // the client went away or was evicted while the handler ran
        }
        if (call.deferralRefused) {
            const std::string backpressure = encodeReply(
                errorPayload("Too many pending deferred replies on this connection", "client-backpressure"),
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
        const std::string errReply = encodeReply(errorPayload("request too large", "request-too-large"));
        m_buffers.erase(socket);
        if (!socket->writeAndFlush(errReply) || socket->bytesToWrite() == 0) {
            onClientDisconnected(socket);
        } else {
            socket->closeAfterWrite = true;
            socket->setReadEnabled(false);
        }
        return;
    }

    if (serverGuard && guard && m_clients.contains(socket) && (peerClosed || readError)) {
        // A client may send its requests, close only its sending side and read
        // the replies. One that closed the connection reports a hang-up instead.
        pollfd pfd{socket->fd, 0, 0};
        const bool stillReading = peerClosed && socket->isConnected()
            && ::poll(&pfd, 1, 0) >= 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) == 0;
        if (stillReading && (socket->bytesToWrite() > 0 || awaitsReplies(socket))) {
            socket->closeAfterWrite = true;
            socket->setReadEnabled(false);
        } else {
            onClientDisconnected(socket);
        }
    }
}

std::string IpcServer::replyFor(ClientConnection *socket, std::string_view line)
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
            orderIt->second.inFlightMultiplexed.insert(m_handlerCall->request);
        } else if (!m_handlerCall->hasFifoSeq) {
            m_handlerCall->fifoSeq = orderIt->second.nextFifoSeq++;
            m_handlerCall->hasFifoSeq = true;
        }
    };
    const auto encodeCurrent = [this](Json payload) {
        if (m_handlerCall != nullptr && m_handlerCall->context.hasRequestId) {
            return encodeReply(std::move(payload), true, m_handlerCall->context.requestId);
        }
        return encodeReply(std::move(payload));
    };

    const auto parsed = muzaiten::native::parseJson(line);
    if (!parsed || !parsed->is_object()) {
        assignOrderSlot();
        return encodeCurrent(errorPayload("invalid request: expected a JSON object per line"));
    }
    const Json &request = *parsed;
    if (m_handlerCall != nullptr && m_handlerCall->socket == socket) {
        if (const Json *rawId = muzaiten::native::findField(request, "request_id"); rawId != nullptr) {
            if (rawId->is_number()) {
                const std::int64_t intId = int64Value(*rawId, 0);
                if (intId > 0) {
                    m_handlerCall->context.hasRequestId = true;
                    m_handlerCall->context.requestId = intId;
                }
            } else if (rawId->is_string()) {
                if (!rawId->get_ref<const std::string &>().empty()) {
                    m_handlerCall->context.hasRequestId = true;
                    m_handlerCall->context.requestId = *rawId;
                }
            }
        }
    }
    assignOrderSlot();

    const std::string command = muzaiten::native::getString(request, "command");
    if (command.empty()) {
        return encodeCurrent(errorPayload("missing \"command\""));
    }
    if (!m_handler) {
        return encodeCurrent(errorPayload("server not ready"));
    }

    static const Json kEmptyObject = Json::object();
    const Json *argsPtr = muzaiten::native::getObject(request, "args");
    const Json &args = argsPtr != nullptr ? *argsPtr : kEmptyObject;
    if (m_handlerCall != nullptr && m_handlerCall->socket == socket) {
        auto &ctx = m_handlerCall->context;
        const std::string rawClientId = stringValue(envelopeValue(request, args, "client_id"));
        const std::string reqClientId(muzaiten::native::trim(rawClientId));
        if (!reqClientId.empty()) {
            ctx.clientId = reqClientId;
        }
        const std::string rawActorId = stringValue(envelopeValue(request, args, "actor_id"));
        const std::string reqActorId(muzaiten::native::trim(rawActorId));
        if (!reqActorId.empty()) {
            ctx.actorId = reqActorId;
        } else if (ctx.actorId.empty() && !reqClientId.empty()) {
            ctx.actorId = reqClientId;
        }
        ctx.hasStoreGeneration = hasEnvelopeKey(request, args, "store_generation");
        if (ctx.hasStoreGeneration) {
            ctx.storeGeneration = stringValue(envelopeValue(request, args, "store_generation"));
        }
        if (hasEnvelopeKey(request, args, "incarnation")) {
            const std::int64_t inc = int64Value(envelopeValue(request, args, "incarnation"), 0);
            if (inc > 0) {
                ctx.incarnation = static_cast<std::uint64_t>(inc);
            }
        }
        if (hasEnvelopeKey(request, args, "command_id")) {
            const std::int64_t cmdId = int64Value(envelopeValue(request, args, "command_id"), 0);
            if (cmdId > 0) {
                ctx.commandId = static_cast<std::uint64_t>(cmdId);
            }
        }
        if (hasEnvelopeKey(request, args, "not_after_ms")) {
            const Json &notAfterVal = envelopeValue(request, args, "not_after_ms");
            if (notAfterVal.is_number()) {
                ctx.notAfterMs = static_cast<std::int64_t>(notAfterVal.get<double>());
            }
        }
        ctx.canonicalPayloadHash = computeCanonicalPayloadHash(command, args);

        // Per-request access tier downgrade (non-escalation enforced; `hello` handles
        // persistent connection narrowing in its own handler). Only inspect top-level
        // request envelope keys so command arguments named "tier" (such as artwork
        // pixel tier in debug-telemetry-explain-artwork) are never intercepted.
        const bool hasAccessTier = request.contains("access_tier");
        const bool hasTierOverride = hasAccessTier || request.contains("tier");
        if (hasTierOverride && command != "hello") {
            const std::string tierText = hasAccessTier
                ? muzaiten::native::getString(request, "access_tier")
                : muzaiten::native::getString(request, "tier");
            const auto parsedTier = muzaiten::parseAccessTier(tierText);
            if (!parsedTier.has_value()) {
                return encodeCurrent(errorPayload("Unknown access tier", "invalid-tier"));
            }
            std::optional<bool> interactiveOpt;
            if (request.contains("interactive")) {
                interactiveOpt = muzaiten::native::getBool(request, "interactive", false);
            }
            const auto requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsedTier, interactiveOpt);
            if (!ctx.capabilities.canNarrowTo(requestedCaps)) {
                return encodeCurrent(errorPayload("Request cannot escalate beyond connection access tier",
                                                  "unauthorized-tier"));
            }
            ctx.capabilities = ctx.capabilities.narrowTo(requestedCaps);
        }
    }
    return encodeCurrent(m_handler(command, args));
}
