#pragma once

#include "core/RuntimeIdentity.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <QByteArray>
#include <QQueue>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

// Headless async client for Muzaiten's newline-delimited JSON runtime socket.
//
// Manages connection lifecycle, automatic `hello` session negotiation and
// `subscribe` activation, FIFO pipelined command replies separated from server
// push events, automatic sliced `sync` recovery on `rebase-required`, and
// explicit reconnect preserving persistent `(client_id, actor_id)` identity.
class RuntimeIpcClient final {
public:
    enum class State {
        Disconnected,
        Connecting,
        Handshaking,
        Ready,
    };

    struct Options {
        QString clientId;
        QString actorId;
        std::optional<muzaiten::AccessTier> accessTier;
        std::optional<bool> interactive;
        QString storeGeneration;
        bool requireGeneration = false;
        bool autoSubscribe = true;
        QStringList subscribeDomains = {
            QStringLiteral("queue"),
            QStringLiteral("playback"),
            QStringLiteral("milestones"),
            QStringLiteral("prompts"),
        };
        std::optional<quint64> sinceRevision;
        bool autoAckEvents = false;
        bool autoRebaseOnRequired = true;
        int rebaseSliceOffset = 0;
        int rebaseSliceLimit = 100;
        bool rebaseSliceAroundCurrent = true;
        qsizetype maxInboundLineBytes = 16 * 1024 * 1024;
    };

    using ReplyCallback = std::function<void(const muzaiten::native::Json &reply)>;

    explicit RuntimeIpcClient(muzaiten::native::EventLoop *loop = nullptr);
    explicit RuntimeIpcClient(Options options, muzaiten::native::EventLoop *loop = nullptr);
    ~RuntimeIpcClient();

    RuntimeIpcClient(const RuntimeIpcClient &) = delete;
    RuntimeIpcClient &operator=(const RuntimeIpcClient &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    const Options &options() const { return m_options; }
    void setOptions(Options options);
    void setClientIdentity(const QString &clientId, const QString &actorId = {});
    void setAccessTier(std::optional<muzaiten::AccessTier> tier, std::optional<bool> interactive = std::nullopt);
    void setStoreGeneration(const QString &storeGeneration, bool requireGeneration = false);
    void setSubscribeDomains(const QStringList &domains);
    void setAutoAckEvents(bool enabled);
    void setAutoRebaseOnRequired(bool enabled);
    void setRebaseSlice(int offset, int limit, bool aroundCurrent = false);

    State state() const { return m_state; }
    bool isConnected() const;
    bool isReady() const { return m_state == State::Ready; }
    bool isSubscribed() const { return m_subscribed; }
    QString socketPath() const { return m_socketPath; }
    QString clientId() const;
    QString actorId() const;
    QString storeGeneration() const { return m_negotiatedGeneration; }
    quint64 incarnation() const { return m_incarnation; }
    quint64 lastSeenRevision() const { return m_lastSeenRevision; }
    quint64 lastAcknowledgedRevision() const { return m_lastAcknowledgedRevision; }
    qsizetype pendingCommandCount() const { return m_inFlight.size() + m_queued.size(); }

    void connectToRuntime(const QString &stateDir);
    void connectToSocket(const QString &socketPath);
    bool reconnect();
    void disconnectFromRuntime();

    bool sendCommand(const QString &command, const muzaiten::native::Json &args = muzaiten::native::Json::object(), ReplyCallback callback = {});
    bool subscribe(const QStringList &domains = {}, std::optional<quint64> sinceRevision = std::nullopt,
                   ReplyCallback callback = {});

    bool requestRuntimeInfo(ReplyCallback callback = {});
    bool requestStatus(ReplyCallback callback = {});
    bool requestDiagnostics(ReplyCallback callback = {});
    bool requestQueueSlice(int offset, int limit, bool aroundCurrent = false, ReplyCallback callback = {});
    bool requestSyncSlice(int offset, int limit, bool aroundCurrent = false, ReplyCallback callback = {});
    bool setRepeatMode(const QString &mode, ReplyCallback callback = {});
    bool setShuffleMode(const QString &mode, ReplyCallback callback = {});
    bool acknowledgeRevision(quint64 revision, ReplyCallback callback = {});
    bool requestRuntimeShutdown(bool wait = false, ReplyCallback callback = {});

    muzaiten::native::Signal<State> stateChanged;
    muzaiten::native::Signal<> ready;
    muzaiten::native::Signal<> disconnected;
    muzaiten::native::Signal<const muzaiten::native::Json &> eventReceived;
    muzaiten::native::Signal<quint64, quint64, quint64> rebaseRequired;
    muzaiten::native::Signal<const muzaiten::native::Json &> rebased;
    muzaiten::native::Signal<const QString &, const QString &> rebaseFailed;
    muzaiten::native::Signal<const QString &, const QString &> handshakeFailed;
    muzaiten::native::Signal<const QString &> transportError;
    muzaiten::native::Signal<const QString &> protocolError;

private:
    struct PendingCommand {
        QString command;
        muzaiten::native::Json args = muzaiten::native::Json::object();
        ReplyCallback callback;
        bool internal = false;
    };

    void ensurePersistentIdentity();
    void setState(State next);
    void closeNativeSocket() noexcept;
    void teardownSocket(const QString &failCode, const QString &failMessage, bool emitDisconnectedSignal);
    void failCommands(QQueue<PendingCommand> &queue, const QString &code, const QString &message);
    bool flushWriteBuffer();
    bool writeCommandImmediate(const QString &command, const muzaiten::native::Json &args, ReplyCallback callback, bool internal);
    void flushQueuedCommands();
    void beginHandshake();
    void beginAutoSubscribe();
    void finishReadyTransition();
    void attachConnectedNotifiers(quint64 epoch);
    void updateSocketWatch() noexcept;
    void onSocketConnected(quint64 epoch);
    void onSocketReadyRead(quint64 epoch);
    void onSocketWriteReady(quint64 epoch);
    void onSocketDisconnected(quint64 epoch);
    void onSocketError(quint64 epoch, bool isPeerClosed, const QString &errorString);
    void handleMessage(quint64 epoch, const muzaiten::native::Json &message);
    void handleReply(quint64 epoch, const muzaiten::native::Json &reply);
    void handleEvent(quint64 epoch, const muzaiten::native::Json &event);
    void updateMetadataFromPayload(const muzaiten::native::Json &payload);
    void triggerRebaseRecovery(quint64 epoch, quint64 acknowledgedRevision,
                               quint64 currentRevision, quint64 droppedDeltas);
    void startRebaseSync(quint64 epoch);

    static muzaiten::native::Json buildSliceArgs(int offset, int limit, bool aroundCurrent);
    static muzaiten::native::Json errorReply(const QString &code, const QString &message);

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    Options m_options;
    int m_fd = -1;
    bool m_connecting = false;
    bool m_connected = false;
    bool m_fdWatched = false;
    bool m_watchWrite = false;
    QString m_socketPath;
    State m_state = State::Disconnected;
    quint64 m_connectionEpoch = 0;
    QByteArray m_readBuffer;
    QByteArray m_writeBuffer;
    qsizetype m_writeOffset = 0;
    QQueue<PendingCommand> m_inFlight;
    QQueue<PendingCommand> m_queued;

    QString m_negotiatedClientId;
    QString m_negotiatedActorId;
    QString m_negotiatedGeneration;
    quint64 m_incarnation = 0;
    quint64 m_lastSeenRevision = 0;
    quint64 m_lastAcknowledgedRevision = 0;
    bool m_subscribed = false;
    bool m_rebaseInFlight = false;
    bool m_rebasePendingAgain = false;
};
