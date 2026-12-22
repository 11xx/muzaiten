#pragma once

#include "core/SecretRedactor.h"
#include "ipc/IpcPolicy.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "native/Sockets.h"

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <memory>
#include <optional>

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
    using Handler = std::function<muzaiten::native::Json(const QString &command, const muzaiten::native::Json &args)>;
    using Reply = std::function<void(const muzaiten::native::Json &payload)>;
    using DisconnectHandler = std::function<void()>;

    struct ClientLimits {
        qsizetype maxRequestBytes = 64 * 1024;
        qsizetype maxOutboundBytes = 2 * 1024 * 1024;
        qsizetype maxReadyReplyBytes = 2 * 1024 * 1024;
        int maxPendingDeferredReplies = 32;
        int maxPendingArtworkDeferredReplies = 0; // 0 = auto cap reserving interactive slots
        int maxDeltaBacklog = 64;
    };

    enum class DeferCategory {
        Interactive = 0,
        BulkArtwork = 1,
    };

    struct ExternalPin {
        QString pinId;
        QString owner;
        QString reason;
        QString baseGeneration;
        qint64 bytesHeld = 0;
        bool reclaimable = false;
    };

    struct RequestContext {
        quint64 connectionId = 0;
        quint64 requestSeq = 0;
        QString clientId;
        QString actorId;
        muzaiten::ipc::ClientCapabilities capabilities;
        QString storeGeneration;
        bool hasStoreGeneration = false;
        bool requireGeneration = false;
        quint64 incarnation = 0;
        quint64 commandId = 0;
        std::optional<qint64> notAfterMs;
        QByteArray canonicalPayloadHash;
        muzaiten::native::Json requestId;
        bool hasRequestId = false;
    };

    struct ServerStats {
        quint64 totalDroppedDeltas = 0;
        quint64 totalRebaseTransitions = 0;
        quint64 evictedSlowClients = 0;
        quint64 refusedDeferredReplies = 0;
        QString lastEvictedClientId;
        QString lastEvictionReason;
    };

    // Process-lifetime atomic profile ownership lock (shared with desktop/runtime
    // startup so contenders fail before opening stores or touching live sockets).
    class ProfileLock final {
    public:
        ProfileLock();
        ~ProfileLock();
        ProfileLock(const ProfileLock &) = delete;
        ProfileLock &operator=(const ProfileLock &) = delete;

        bool acquire(const QString &stateDir);
        void release();
        bool isHeld() const { return m_lock != nullptr; }
        QString lastError() const { return m_lastError; }

    private:
        std::unique_ptr<muzaiten::native::LockFile> m_lock;
        QString m_stateDir;
        QString m_lastError;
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
    quint64 requester() const;
    const RequestContext *currentRequest() const;
    quint64 currentIpcClientId() const;
    // Returns whether `requester` (from requester()) is still an open, live
    // client connection able to receive a reply.
    bool isRequesterConnected(quint64 requester) const;

    // Session & subscription controls for the currently executing handler call.
    bool configureCurrentClient(const QString &clientId, const QString &actorId,
                                std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps,
                                std::optional<bool> requireGeneration,
                                QString *errorCode = nullptr, QString *errorMessage = nullptr);
    void setCurrentClientSubscribed(bool subscribed, const QStringList &domains = {},
                                    quint64 initialAckRevision = 0);
    bool acknowledgeCurrentClientRevision(quint64 revision, bool *rebaseRequiredOut = nullptr,
                                          quint64 *droppedDeltasOut = nullptr);
    quint64 clearCurrentClientRebase(quint64 rebasedRevision);
    bool isCurrentClientSubscribed(const QString &domain = {}) const;

    // Non-blocking bounded event push to subscribed clients (or one target
    // client when `onlyClientId` is non-zero). Transitions stalled or backlogged
    // clients to rebase-required without blocking playback or healthy clients.
    void publishEvent(const QString &domain, quint64 revision, const muzaiten::native::Json &eventPayload,
                      quint64 onlyClientId = 0);

    // Non-blocking targeted single-client event push by connectionId
    // (`currentIpcClientId()`). Never broadcasts globally, does not require
    // `subscribe`, and does not perturb delta-revision ack/rebase tracking.
    // Returns false if the client is gone or would exceed `maxOutboundBytes`.
    bool sendEventToClient(quint64 clientId, const muzaiten::native::Json &eventPayload);

    // Un-reclaimable external pin accounting reported in diagnosticsJson().
    void registerExternalPin(ExternalPin pin);
    void releaseExternalPin(const QString &pinId);
    QVector<ExternalPin> externalPins() const;

    ServerStats stats() const { return m_stats; }
    int connectedClientCount() const { return static_cast<int>(m_clients.size()); }
    muzaiten::native::Json diagnosticsJson(quint64 currentRuntimeRevision = 0) const;

    // Listens at the given path, taking an
    // atomic per-state lock before removing any stale socket file. False +
    // lastError() on failure; never fatal to the app.
    bool listen(QString path, QString lockPath = {});
    bool listenForDesktop(const QString &stateDir);
    bool listenForDesktopRemote(const QString &stateDir);
    bool listenForRuntime(const QString &stateDir);
    QString serverPath() const;
    QString lastError() const;

    muzaiten::native::Signal<quint64> clientDisconnected;
    muzaiten::native::Signal<quint64> clientOutboundDrained;

private:
    class ClientConnection;

    struct ReplyOrder {
        quint64 nextRequest = 0;
        quint64 nextFifoSeq = 0;
        quint64 nextReply = 0;
        qsizetype readyBytes = 0;
        int pendingDeferred = 0;
        int pendingArtworkDeferred = 0;
        QSet<quint64> deferredRequests;
        QSet<quint64> artworkDeferredRequests;
        QSet<quint64> inFlightMultiplexed;
        QHash<quint64, QByteArray> ready;
        QHash<quint64, DisconnectHandler> disconnectHandlers;
    };

    struct ClientSession {
        quint64 connectionId = 0;
        QString clientId;
        QString actorId;
        muzaiten::ipc::ClientCapabilities capabilities;
        bool requireGeneration = false;
        bool subscribed = false;
        QSet<QString> subscribedDomains;
        quint64 acknowledgedRevision = 0;
        quint64 lastOfferedRevision = 0;
        quint64 latestSkippedRevision = 0;
        int unackedDeltas = 0;
        bool rebaseRequired = false;
        bool rebaseNoticePending = false;
        quint64 droppedDeltas = 0;
        quint64 rebaseTransitions = 0;
        qsizetype peakOutboundBytes = 0;
    };

    struct HandlerCall {
        ClientConnection *socket = nullptr;
        quint64 request = 0;
        quint64 fifoSeq = 0;
        bool hasFifoSeq = false;
        bool deferred = false;
        bool deferralRefused = false;
        RequestContext context;
    };

    void onNewConnection();
    void onReadyRead(ClientConnection *socket);
    void onWriteReady(ClientConnection *socket);
    void onBytesWritten(ClientConnection *socket);
    void onClientDisconnected(ClientConnection *socket);
    void scheduleClientDisconnect(ClientConnection *socket);
    QByteArray encodeReply(muzaiten::native::Json payload, bool hasRequestId = false,
                           const muzaiten::native::Json &requestId = nullptr,
                           bool preserveLastFmAuthUrl = false) const;
    QByteArray encodeEvent(muzaiten::native::Json payload) const;
    QByteArray replyFor(ClientConnection *socket, const QByteArray &line);
    bool writeOutboundChunk(ClientConnection *socket, const QByteArray &chunk);
    void answer(ClientConnection *socket, quint64 request, quint64 fifoSeq, const QByteArray &reply);
    void answerMultiplexed(ClientConnection *socket, quint64 request, const QByteArray &reply);
    void evictSlowClient(ClientConnection *socket, const QString &reason);
    void tryFlushRebaseNotice(ClientConnection *socket);
    int effectiveArtworkDeferredLimit() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::UnixServerSocket m_server;
    bool m_acceptWatched = false;
    Handler m_handler;
    ClientLimits m_limits;
    const muzaiten::SecretRedactor *m_redactor = nullptr;
    muzaiten::ipc::ClientCapabilities m_defaultCapabilities = muzaiten::ipc::ClientCapabilities::legacyDefault();
    quint64 m_nextConnId = 0;
    QHash<quint64, ClientConnection *> m_byConnId;
    QHash<ClientConnection *, std::shared_ptr<ClientConnection>> m_ownedClients;
    QHash<ClientConnection *, QByteArray> m_buffers;
    QHash<ClientConnection *, ReplyOrder> m_replyOrder;
    QHash<ClientConnection *, ClientSession> m_clients;
    QHash<QString, ExternalPin> m_externalPins;
    ServerStats m_stats;
    HandlerCall *m_handlerCall = nullptr;
    std::unique_ptr<muzaiten::native::LockFile> m_lock;
    std::unique_ptr<muzaiten::native::LockFile> m_desktopLock;
    QString m_desktopState;
    QString m_desktopRemoteState;
    QString m_path;
    QString m_lastError;
};
