#pragma once

#include "core/RuntimeIdentity.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
        std::string clientId;
        std::string actorId;
        std::optional<muzaiten::AccessTier> accessTier;
        std::optional<bool> interactive;
        std::string storeGeneration;
        bool requireGeneration = false;
        bool autoSubscribe = true;
        std::vector<std::string> subscribeDomains = {
            "queue",
            "playback",
            "milestones",
            "prompts",
        };
        std::optional<std::uint64_t> sinceRevision;
        bool autoAckEvents = false;
        bool autoRebaseOnRequired = true;
        int rebaseSliceOffset = 0;
        int rebaseSliceLimit = 100;
        bool rebaseSliceAroundCurrent = true;
        std::size_t maxInboundLineBytes = 16 * 1024 * 1024;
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
    void setClientIdentity(std::string_view clientId, std::string_view actorId = {});
    void setAccessTier(std::optional<muzaiten::AccessTier> tier, std::optional<bool> interactive = std::nullopt);
    void setStoreGeneration(std::string_view storeGeneration, bool requireGeneration = false);
    void setSubscribeDomains(const std::vector<std::string> &domains);
    void setAutoAckEvents(bool enabled);
    void setAutoRebaseOnRequired(bool enabled);
    void setRebaseSlice(int offset, int limit, bool aroundCurrent = false);

    State state() const { return m_state; }
    bool isConnected() const;
    bool isReady() const { return m_state == State::Ready; }
    bool isSubscribed() const { return m_subscribed; }
    std::string socketPath() const { return m_socketPath; }
    std::string clientId() const;
    std::string actorId() const;
    std::string storeGeneration() const { return m_negotiatedGeneration; }
    std::uint64_t incarnation() const { return m_incarnation; }
    std::uint64_t lastSeenRevision() const { return m_lastSeenRevision; }
    std::uint64_t lastAcknowledgedRevision() const { return m_lastAcknowledgedRevision; }
    std::size_t pendingCommandCount() const { return m_inFlight.size() + m_queued.size(); }

    void connectToRuntime(std::string_view stateDir);
    void connectToSocket(std::string_view socketPath);
    bool reconnect();
    void disconnectFromRuntime();

    bool sendCommand(std::string_view command, const muzaiten::native::Json &args = muzaiten::native::Json::object(),
                     ReplyCallback callback = {});
    bool subscribe(const std::vector<std::string> &domains = {}, std::optional<std::uint64_t> sinceRevision = std::nullopt,
                   ReplyCallback callback = {});

    bool requestRuntimeInfo(ReplyCallback callback = {});
    bool requestStatus(ReplyCallback callback = {});
    bool requestDiagnostics(ReplyCallback callback = {});
    bool requestQueueSlice(int offset, int limit, bool aroundCurrent = false, ReplyCallback callback = {});
    bool requestSyncSlice(int offset, int limit, bool aroundCurrent = false, ReplyCallback callback = {});
    bool setRepeatMode(std::string_view mode, ReplyCallback callback = {});
    bool setShuffleMode(std::string_view mode, ReplyCallback callback = {});
    bool acknowledgeRevision(std::uint64_t revision, ReplyCallback callback = {});
    bool requestRuntimeShutdown(bool wait = false, ReplyCallback callback = {});

    muzaiten::native::Signal<State> stateChanged;
    muzaiten::native::Signal<> ready;
    muzaiten::native::Signal<> disconnected;
    muzaiten::native::Signal<const muzaiten::native::Json &> eventReceived;
    muzaiten::native::Signal<std::uint64_t, std::uint64_t, std::uint64_t> rebaseRequired;
    muzaiten::native::Signal<const muzaiten::native::Json &> rebased;
    muzaiten::native::Signal<const std::string &, const std::string &> rebaseFailed;
    muzaiten::native::Signal<const std::string &, const std::string &> handshakeFailed;
    muzaiten::native::Signal<const std::string &> transportError;
    muzaiten::native::Signal<const std::string &> protocolError;

private:
    struct PendingCommand {
        std::string command;
        muzaiten::native::Json args = muzaiten::native::Json::object();
        ReplyCallback callback;
        bool internal = false;
    };

    void ensurePersistentIdentity();
    void setState(State next);
    void closeNativeSocket() noexcept;
    void teardownSocket(std::string_view failCode, std::string_view failMessage, bool emitDisconnectedSignal);
    void failCommands(std::deque<PendingCommand> &queue, std::string_view code, std::string_view message);
    bool flushWriteBuffer();
    bool writeCommandImmediate(std::string_view command, const muzaiten::native::Json &args, ReplyCallback callback, bool internal);
    void flushQueuedCommands();
    void beginHandshake();
    void beginAutoSubscribe();
    void finishReadyTransition();
    void attachConnectedNotifiers(std::uint64_t epoch);
    void updateSocketWatch() noexcept;
    void onSocketConnected(std::uint64_t epoch);
    void onSocketReadyRead(std::uint64_t epoch);
    void onSocketWriteReady(std::uint64_t epoch);
    void onSocketDisconnected(std::uint64_t epoch);
    void onSocketError(std::uint64_t epoch, bool isPeerClosed, std::string_view errorString);
    void handleMessage(std::uint64_t epoch, const muzaiten::native::Json &message);
    void handleReply(std::uint64_t epoch, const muzaiten::native::Json &reply);
    void handleEvent(std::uint64_t epoch, const muzaiten::native::Json &event);
    void updateMetadataFromPayload(const muzaiten::native::Json &payload);
    void triggerRebaseRecovery(std::uint64_t epoch, std::uint64_t acknowledgedRevision,
                               std::uint64_t currentRevision, std::uint64_t droppedDeltas);
    void startRebaseSync(std::uint64_t epoch);

    static muzaiten::native::Json buildSliceArgs(int offset, int limit, bool aroundCurrent);
    static muzaiten::native::Json errorReply(std::string_view code, std::string_view message);

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    Options m_options;
    int m_fd = -1;
    bool m_connecting = false;
    bool m_connected = false;
    bool m_fdWatched = false;
    bool m_watchWrite = false;
    std::string m_socketPath;
    State m_state = State::Disconnected;
    std::uint64_t m_connectionEpoch = 0;
    std::string m_readBuffer;
    std::string m_writeBuffer;
    std::size_t m_writeOffset = 0;
    std::deque<PendingCommand> m_inFlight;
    std::deque<PendingCommand> m_queued;

    std::string m_negotiatedClientId;
    std::string m_negotiatedActorId;
    std::string m_negotiatedGeneration;
    std::uint64_t m_incarnation = 0;
    std::uint64_t m_lastSeenRevision = 0;
    std::uint64_t m_lastAcknowledgedRevision = 0;
    bool m_subscribed = false;
    bool m_rebaseInFlight = false;
    bool m_rebasePendingAgain = false;
};
