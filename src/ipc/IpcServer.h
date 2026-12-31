#pragma once

#include "core/SecretRedactor.h"
#include "ipc/IpcPolicy.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "native/Sockets.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Newline-delimited JSON command socket (the muzaiten endpoint).
//
// Owns the AF_UNIX listening socket, framing, parse errors, per-client
// access-tier session ceilings, universal secret redaction on outbound
// payloads, and bounded per-client offering (outbound byte cap, pending
// deferred-reply cap, delta backlog cap with rebase transition or slow-client
// eviction).
//
// Requests look like {"command": "status", "args": {...}}, one per line, and
// may carry envelope fields (request_id, actor_id, client_id, store_generation,
// incarnation, command_id, not_after_ms, access_tier). Requests bearing a valid
// top-level request_id are multiplexed: their replies echo request_id and flush
// immediately on completion without head-of-line blocking behind other requests.
// Requests without request_id preserve strict FIFO reply ordering.
class IpcServer final {
public:
    using Handler = std::function<muzaiten::native::Json(const std::string &command, const muzaiten::native::Json &args)>;
    using Reply = std::function<void(muzaiten::native::Json payload)>;
    using DisconnectHandler = std::function<void()>;
    using ReplyEnding = std::function<muzaiten::native::Json(muzaiten::native::Json payload)>;

    struct ClientLimits {
        std::size_t maxRequestBytes = 64 * 1024;
        std::size_t maxOutboundBytes = 2 * 1024 * 1024;
        std::size_t maxReadyReplyBytes = 2 * 1024 * 1024;
        int maxPendingDeferredReplies = 32;
        int maxPendingArtworkDeferredReplies = 0; // 0 = auto cap reserving interactive slots
        int maxDeltaBacklog = 64;
        // Connections beyond this get one "too-many-clients" line and are closed,
        // so a program that leaks connections cannot use up the file descriptors
        // that playback and the library need.
        int maxClients = 256;
    };

    enum class DeferCategory {
        Interactive = 0,
        BulkArtwork = 1,
    };

    struct ExternalPin {
        std::string pinId;
        std::string owner;
        std::string reason;
        std::string baseGeneration;
        std::int64_t bytesHeld = 0;
        bool reclaimable = false;
    };

    struct RequestContext {
        std::uint64_t connectionId = 0;
        std::uint64_t requestSeq = 0;
        std::string clientId;
        std::string actorId;
        muzaiten::ipc::ClientCapabilities capabilities;
        std::string storeGeneration;
        bool hasStoreGeneration = false;
        bool requireGeneration = false;
        std::uint64_t incarnation = 0;
        std::uint64_t commandId = 0;
        std::optional<std::int64_t> notAfterMs;
        std::vector<std::uint8_t> canonicalPayloadHash;
        muzaiten::native::Json requestId;
        bool hasRequestId = false;
    };

    struct ServerStats {
        std::uint64_t totalDroppedDeltas = 0;
        std::uint64_t totalRebaseTransitions = 0;
        std::uint64_t evictedSlowClients = 0;
        std::uint64_t refusedDeferredReplies = 0;
        std::string lastEvictedClientId;
        std::string lastEvictionReason;
    };

    // Process-lifetime atomic profile ownership lock (shared with desktop/runtime
    // startup so contenders fail before opening stores or touching live sockets).
    class ProfileLock final {
    public:
        ProfileLock();
        ~ProfileLock();
        ProfileLock(const ProfileLock &) = delete;
        ProfileLock &operator=(const ProfileLock &) = delete;

        bool acquire(std::string_view stateDir);
        void release();
        bool isHeld() const { return m_lock != nullptr; }
        std::string lastError() const { return m_lastError; }

    private:
        std::unique_ptr<muzaiten::native::LockFile> m_lock;
        std::string m_stateDir;
        std::string m_lastError;
    };

    explicit IpcServer(muzaiten::native::EventLoop *loop = nullptr);
    ~IpcServer();

    IpcServer(const IpcServer &) = delete;
    IpcServer &operator=(const IpcServer &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setHandler(Handler handler);
    void setLimits(ClientLimits limits);
    ClientLimits limits() const { return m_limits; }
    void setRedactor(const muzaiten::SecretRedactor *redactor);
    void setDefaultCapabilities(muzaiten::ipc::ClientCapabilities capabilities);
    muzaiten::ipc::ClientCapabilities defaultCapabilities() const { return m_defaultCapabilities; }

    // Called by the handler while it runs: the request is answered by the
    // first call of the returned Reply, from any later point on the owning
    // thread, and the handler's return value is discarded. Replies to later
    // requests on the same connection wait for it. When `onDisconnect` is
    // given, it runs if the client disconnects before this request is answered.
    // Outside a handler call, or when the client's pending deferred-reply
    // budget is exhausted, returns an empty Reply. In the exhausted case the
    // request is marked backpressured so onReadyRead emits client-backpressure
    // and callers abort without executing side effects.
    Reply deferReply(DisconnectHandler onDisconnect = {});
    Reply deferReply(DeferCategory category, DisconnectHandler onDisconnect = {});
    // Deferred reply for interactive browser authorization URLs (Last.fm auth).
    // Applies full SecretRedactor scrubbing to all fields while preserving a
    // verified https://www.last.fm/api/auth/ launch URL in top-level "url".
    Reply deferAuthUrlReply(DisconnectHandler onDisconnect = {});
    bool isCurrentCallDeferralRefused() const;
    // Called by the handler before it defers: `ending` completes the payload of
    // the deferred reply. It runs once, on the first call of the Reply, also when
    // the client has gone by then. It is destroyed with the last copy of a Reply
    // that is never called.
    void setCurrentReplyEnding(ReplyEnding ending);
    std::uint64_t requester() const;
    const RequestContext *currentRequest() const;
    std::uint64_t currentIpcClientId() const;
    // Returns whether `requester` (from requester()) is still an open, live
    // client connection able to receive a reply.
    bool isRequesterConnected(std::uint64_t requester) const;

    // Session & subscription controls for the currently executing handler call.
    bool configureCurrentClient(std::string_view clientId, std::string_view actorId,
                                std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps,
                                std::optional<bool> requireGeneration,
                                std::string *errorCode = nullptr, std::string *errorMessage = nullptr);
    void setCurrentClientSubscribed(bool subscribed, const std::vector<std::string> &domains = {},
                                    std::uint64_t initialAckRevision = 0);
    bool acknowledgeCurrentClientRevision(std::uint64_t revision, bool *rebaseRequiredOut = nullptr,
                                          std::uint64_t *droppedDeltasOut = nullptr);
    std::uint64_t clearCurrentClientRebase(std::uint64_t rebasedRevision);
    bool isCurrentClientSubscribed(std::string_view domain = {}) const;

    // Non-blocking bounded event push to subscribed clients (or one target
    // client when `onlyClientId` is non-zero). Transitions stalled or backlogged
    // clients to rebase-required without blocking playback or healthy clients.
    // True when a client that asked for this domain by name was given the event.
    bool publishEvent(std::string_view domain, std::uint64_t revision, muzaiten::native::Json eventPayload,
                      std::uint64_t onlyClientId = 0);
    // Whether a client that asked for this domain by name receives its next event.
    bool hasReceiver(std::string_view domain) const;

    // Non-blocking targeted single-client event push by connectionId
    // (`currentIpcClientId()`). Never broadcasts globally, does not require
    // `subscribe`, and does not perturb delta-revision ack/rebase tracking.
    // Returns false if the client is gone or would exceed `maxOutboundBytes`.
    bool sendEventToClient(std::uint64_t clientId, muzaiten::native::Json eventPayload);

    // Un-reclaimable external pin accounting reported in diagnosticsJson().
    void registerExternalPin(ExternalPin pin);
    void releaseExternalPin(std::string_view pinId);
    std::vector<ExternalPin> externalPins() const;

    ServerStats stats() const { return m_stats; }
    int connectedClientCount() const { return static_cast<int>(m_clients.size()); }
    muzaiten::native::Json diagnosticsJson(std::uint64_t currentRuntimeRevision = 0) const;

    // Listens at the given path, taking an
    // atomic per-state lock before removing any stale socket file. False +
    // lastError() on failure; never fatal to the app.
    bool listen(std::string path, std::string lockPath = {});
    bool listenForDesktop(std::string_view stateDir);
    bool listenForDesktopRemote(std::string_view stateDir);
    bool listenForRuntime(std::string_view stateDir);
    std::string serverPath() const;
    std::string lastError() const;

    muzaiten::native::Signal<std::uint64_t> clientDisconnected;
    // A client subscribed, or caught up after it was behind.
    muzaiten::native::Signal<> clientReceives;
    muzaiten::native::Signal<std::uint64_t> clientOutboundDrained;

private:
    friend class IpcServerTest;
    class ClientConnection;

    struct ReplyOrder {
        std::uint64_t nextRequest = 0;
        std::uint64_t nextFifoSeq = 0;
        std::uint64_t nextReply = 0;
        std::size_t readyBytes = 0;
        int pendingDeferred = 0;
        int pendingArtworkDeferred = 0;
        std::unordered_set<std::uint64_t> deferredRequests;
        std::unordered_set<std::uint64_t> artworkDeferredRequests;
        std::unordered_set<std::uint64_t> inFlightMultiplexed;
        std::unordered_map<std::uint64_t, std::string> ready;
        std::unordered_map<std::uint64_t, DisconnectHandler> disconnectHandlers;
    };

    struct ClientSession {
        std::uint64_t connectionId = 0;
        std::string clientId;
        std::string actorId;
        muzaiten::ipc::ClientCapabilities capabilities;
        bool requireGeneration = false;
        bool subscribed = false;
        std::unordered_set<std::string> subscribedDomains;
        std::uint64_t acknowledgedRevision = 0;
        std::uint64_t lastOfferedRevision = 0;
        std::uint64_t latestSkippedRevision = 0;
        int unackedDeltas = 0;
        bool rebaseRequired = false;
        bool rebaseNoticePending = false;
        std::uint64_t droppedDeltas = 0;
        std::uint64_t rebaseTransitions = 0;
        std::size_t peakOutboundBytes = 0;
    };

    struct HandlerCall {
        ClientConnection *socket = nullptr;
        std::uint64_t request = 0;
        std::uint64_t fifoSeq = 0;
        bool hasFifoSeq = false;
        bool deferred = false;
        bool deferralRefused = false;
        ReplyEnding ending;
        RequestContext context;
    };

    void watchListener();
    void pauseListener();
    static Reply endWith(ReplyEnding ending, muzaiten::native::AliveToken serverAlive, Reply deliver);
    void onNewConnection();
    void onReadyRead(ClientConnection *socket);
    void onWriteReady(ClientConnection *socket);
    void onBytesWritten(ClientConnection *socket);
    void onClientDisconnected(ClientConnection *socket);
    void scheduleClientDisconnect(ClientConnection *socket);
    std::string encodeReply(muzaiten::native::Json payload, bool hasRequestId = false,
                            const muzaiten::native::Json &requestId = nullptr,
                            bool preserveLastFmAuthUrl = false) const;
    std::string encodeEvent(muzaiten::native::Json payload) const;
    std::string replyFor(ClientConnection *socket, std::string_view line);
    bool awaitsReplies(ClientConnection *socket) const;
    bool writeOutboundChunk(ClientConnection *socket, std::string_view chunk);
    void answer(ClientConnection *socket, std::uint64_t request, std::uint64_t fifoSeq, std::string_view reply);
    void answerMultiplexed(ClientConnection *socket, std::uint64_t request, std::string_view reply);
    void evictSlowClient(ClientConnection *socket, std::string_view reason);
    void tryFlushRebaseNotice(ClientConnection *socket);
    int effectiveArtworkDeferredLimit() const;
    bool testSetClientWatchFlags(std::uint64_t connId, bool readEnabled, bool writeEnabled);
    bool testIsClientWatched(std::uint64_t connId) const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::UnixServerSocket m_server;
    bool m_acceptWatched = false;
    Handler m_handler;
    ClientLimits m_limits;
    const muzaiten::SecretRedactor *m_redactor = nullptr;
    muzaiten::ipc::ClientCapabilities m_defaultCapabilities = muzaiten::ipc::ClientCapabilities::legacyDefault();
    std::uint64_t m_nextConnId = 0;
    std::unordered_map<std::uint64_t, ClientConnection *> m_byConnId;
    std::unordered_map<ClientConnection *, std::shared_ptr<ClientConnection>> m_ownedClients;
    std::unordered_map<ClientConnection *, std::string> m_buffers;
    std::unordered_map<ClientConnection *, ReplyOrder> m_replyOrder;
    std::unordered_map<ClientConnection *, ClientSession> m_clients;
    std::unordered_map<std::string, ExternalPin> m_externalPins;
    ServerStats m_stats;
    HandlerCall *m_handlerCall = nullptr;
    std::unique_ptr<muzaiten::native::LockFile> m_lock;
    std::unique_ptr<muzaiten::native::LockFile> m_desktopLock;
    std::string m_desktopState;
    std::string m_desktopRemoteState;
    std::string m_path;
    std::string m_lastError;
};
