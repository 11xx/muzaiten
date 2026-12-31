#include "native_test/NativeAudioDeviceFixtures.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include "app/AppCore.h"
#include "app/DesktopControl.h"
#include "core/MediaRef.h"
#include "core/RuntimeIdentity.h"
#include "core/SecretRedactor.h"
#include "core/TimingHistory.h"
#include "extensions/ExtensionSecrets.h"
#include "harness/ContractFakeBackend.h"
#include "harness/ContractFakeMediaResolver.h"
#include "harness/FaultInjectingTransport.h"
#include "harness/ManualClock.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "player/PlayerCore.h"
#include "runtime/CoreClient.h"
#include "runtime/OutputController.h"
#include "runtime/RuntimeHost.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace muzaiten;
using namespace muzaiten::ipc;
using namespace muzaiten::p4;
using muzaiten::native::Json;

namespace {

std::string trimAscii(std::string_view sv)
{
    std::size_t start = 0;
    while (start < sv.size() && (sv[start] == ' ' || sv[start] == '\t' || sv[start] == '\r' || sv[start] == '\n')) {
        ++start;
    }
    std::size_t end = sv.size();
    while (end > start && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n')) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string toBase64NoPad(std::string_view data, bool urlSafe)
{
    std::string out = muzaiten::native::toBase64(data);
    while (!out.empty() && out.back() == '=') {
        out.pop_back();
    }
    if (urlSafe) {
        for (char &c : out) {
            if (c == '+') c = '-';
            else if (c == '/') c = '_';
        }
    }
    return out;
}

class JsonLineClient final {
public:
    bool connectTo(const std::string &path, int timeoutMs = 2000)
    {
        m_socket.connectToServer(path);
        return nt::waitFor([this] { return m_socket.isConnected(); }, timeoutMs);
    }

    void disconnectNow()
    {
        m_socket.disconnectFromServer();
        (void)nt::waitFor([this] { return m_socket.isUnconnected(); }, 1000);
        m_buffer.clear();
        m_frames.clear();
    }

    bool isConnected() const { return m_socket.isConnected(); }

    void sendRaw(const Json &request)
    {
        const std::string bytes = request.dump() + "\n";
        m_socket.write(bytes);
        m_socket.flush();
    }

    void pumpRead()
    {
        m_buffer += m_socket.readAll();
        std::size_t nl = std::string::npos;
        while ((nl = m_buffer.find('\n')) != std::string::npos) {
            const std::string line = trimAscii(std::string_view(m_buffer).substr(0, nl));
            m_buffer.erase(0, nl + 1);
            if (!line.empty()) {
                m_rawLines.push_back(line);
                auto parsed = muzaiten::native::parseJsonObject(line);
                m_frames.push_back(parsed.has_value() ? std::move(*parsed) : Json::object());
            }
        }
    }

    // Reads frames until a reply frame (carrying "ok") arrives; pushes any
    // interleaved event frames (delta / milestone / prompt / rebase-required)
    // into `eventsOut` in exact arrival order.
    Json requestReply(const Json &request, std::vector<Json> *eventsOut = nullptr,
                      int timeoutMs = 3000)
    {
        sendRaw(request);
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            pumpRead();
            while (!m_frames.empty()) {
                Json frame = std::move(m_frames.front());
                m_frames.pop_front();
                if (frame.contains("ok")) {
                    return frame;
                }
                if (eventsOut != nullptr) {
                    eventsOut->push_back(std::move(frame));
                } else {
                    m_events.push_back(std::move(frame));
                }
            }
            loop.runOnce(5);
        }
        return Json::object();
    }

    std::vector<Json> drainEvents(int waitMs = 30)
    {
        if (waitMs > 0) {
            NT_WAIT(waitMs);
        }
        pumpRead();
        std::vector<Json> out = std::exchange(m_events, {});
        while (!m_frames.empty()) {
            out.push_back(std::move(m_frames.front()));
            m_frames.pop_front();
        }
        return out;
    }

    bool waitForEvent(const std::function<bool(const Json &)> &predicate,
                      std::vector<Json> &collected, int timeoutMs = 3000)
    {
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            pumpRead();
            while (!m_frames.empty()) {
                Json frame = std::move(m_frames.front());
                m_frames.pop_front();
                collected.push_back(frame);
                if (predicate(frame)) {
                    return true;
                }
            }
            loop.runOnce(5);
        }
        return false;
    }

    std::string allRawBytes() const
    {
        std::string joined;
        for (const std::string &line : m_rawLines) {
            joined += line;
            joined += '\n';
        }
        return joined;
    }

    void clearRawLog() { m_rawLines.clear(); }

    nt::TestSocket &socket() { return m_socket; }

private:
    nt::TestSocket m_socket;
    std::string m_buffer;
    std::deque<Json> m_frames;
    std::vector<Json> m_events;
    std::vector<std::string> m_rawLines;
};

Json makeTrackJson(const std::string &name, const std::string &occurrenceId = {})
{
    Json obj = Json::object({
        {"path", "/music/" + name + ".flac"},
        {"title", name},
        {"artist", "Artist"},
        {"duration_ms", 180000},
    });
    if (!occurrenceId.empty()) {
        obj["occurrence_id"] = occurrenceId;
    }
    return obj;
}

Json makeServiceTrackJson(const std::string &item, const std::string &occurrenceId)
{
    return Json::object({
        {"path", MediaRef{"example.provider", item}.toUri()},
        {"title", item},
        {"artist", "Service Artist"},
        {"duration_ms", 200000},
        {"occurrence_id", occurrenceId},
        {"extension_connection_id", "conn-1"},
    });
}

Track makeDsdTrack(const std::string &name, const std::string &occurrenceId)
{
    Track t;
    t.path = "/music/" + name + ".dsf";
    t.title = name;
    t.artistName = "DSD Artist";
    t.codec = "dsf";
    t.durationMs = 240000;
    t.queueOccurrenceId = occurrenceId;
    return t;
}

Track makeLocalTrack(const std::string &name, const std::string &occurrenceId)
{
    Track t;
    t.path = "/music/" + name + ".flac";
    t.title = name;
    t.artistName = "Artist";
    t.durationMs = 180000;
    t.queueOccurrenceId = occurrenceId;
    return t;
}

std::vector<std::string> queueOccurrenceIds(const PlayerCore &player)
{
    std::vector<std::string> out;
    for (const Track &t : player.queue()) {
        out.push_back(t.queueOccurrenceId);
    }
    return out;
}

bool containsStr(const std::vector<std::string> &vec, std::string_view value)
{
    return std::ranges::find(vec, value) != vec.end();
}

} // namespace

class P4IpcBoundaryTest final {
public:
    NT_SUITE(P4IpcBoundaryTest)
        NT_CASE(multiClientReconnectUndoFencingAndDedup)
        NT_CASE(faultTransportAndCoveringMilestonesOverIpc)
        NT_CASE(promptAuthorizationAccessTiersAndSecretRedaction)
        NT_CASE(boundedOfferingStalledSocketAndExternalPins)
        NT_CASE(largeQueueDefaultLimitsAndSyncRecovery)
        NT_CASE(refusedDeferReplyExecutesZeroSideEffects)
        NT_CASE(dedupCacheGlobalBoundsAndReadOnlyBypass)
        NT_CASE(secretRedactorKeysDeepJsonAndLiveRetention)
        NT_CASE(secretRedactorComprehensivePatternsAndThroughput)
        NT_CASE(secretRedactorKeepsLibraryText)
    NT_END_SUITE()

    void initTestCase()
    {
        m_stateRoot = std::make_unique<nt::TempDir>();
        NT_VERIFY(m_stateRoot->isValid());
        m_stateRootEnv = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_stateRoot->pathString());
        m_runtimeDirEnv = std::make_unique<nt::ScopedEnv>("XDG_RUNTIME_DIR", m_stateRoot->pathString());

        m_host = std::make_unique<RuntimeHost>(RuntimeHost::Mode::Inline, [this]() -> PlaybackBackend * {
            m_backend = new ContractFakeBackend();
            return m_backend;
        });
        m_client = std::make_unique<CoreClient>(*m_host, "desktop-inline");

        std::string startupErr;
        auto failConn = m_host->startupFailed.connectScoped(
            [&startupErr](const StartupStorage::Report &r) {
                startupErr = r.summary();
            });

        m_host->setClock(m_clock.monotonicProvider());
        m_host->setStoreGeneration("gen-ipc-1");
        m_host->start(StoreGeneration::select());
        (void)nt::waitFor([&] { return m_client->isReady() || !startupErr.empty(); }, 10000);
        NT_VERIFY2(m_client->isReady(), startupErr);
        NT_VERIFY(drain(*m_client));
        NT_VERIFY2(!ipc().serverPath().empty(), ipc().lastError());

        player().setClock(m_clock.monotonicProvider());
        player().setSessionClock(m_clock.monotonicProvider(), m_clock.wallProvider());
        player().setPathResolver([](const Track &t) { return t.path; });
        output().setClock(m_clock.monotonicProvider());
        output().setTakeoverSettleDelayMs(0);
    }

    void cleanupTestCase()
    {
        if (m_host) {
            bool stopped = false;
            auto stopConn = m_host->stopped.connectScoped([&stopped](bool) {
                stopped = true;
            });
            m_host->shutdown(std::chrono::milliseconds(5000));
            (void)nt::waitFor([&] { return stopped; }, 6000);
            NT_VERIFY(stopped);
        }
        m_client.reset();
        m_host.reset();
        m_runtimeDirEnv.reset();
        m_stateRootEnv.reset();
        m_stateRoot.reset();
    }

    void init()
    {
        m_clock.setNowMs(50000);
        m_clock.setWallMs(1750000000000LL);
        m_host->setStoreGeneration("gen-ipc-1");
        m_host->setDedupPolicy(5000, 64);
        core().setIpcDedupBounds(128, 2 * 1024 * 1024);
        m_host->bumpIncarnation();
        ipc().setLimits(IpcServer::ClientLimits{});
        ipc().setDefaultCapabilities(ClientCapabilities::legacyDefault());
        for (const auto &pin : ipc().externalPins()) {
            ipc().releaseExternalPin(pin.pinId);
        }

        player().setMediaResolver(nullptr);
        player().setPlaybackStartPlanner({});
        player().setRepeatMode(RepeatMode::Off);
        player().setShuffleMode(ShuffleMode::Off);
        player().stop();
        player().resetQueue({}, -1, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().clearQueueUndoHistory();

        output().setClock(m_clock.monotonicProvider());
        output().setPromptTimeoutMs(10000);
        output().setTakeoverSettleDelayMs(0);

        m_backend->autoEmitFirstAudio = true;
        m_backend->allowServiceHandoff = false;
        m_backend->clearSourceStartPendingOverride();
        m_backend->setDuration(180000);
        m_backend->setPosition(0);
        m_backend->resetCallCounters();
        NT_VERIFY(drain(*m_client));
    }

private:
    std::unique_ptr<nt::TempDir> m_stateRoot;
    std::unique_ptr<nt::ScopedEnv> m_stateRootEnv;
    std::unique_ptr<nt::ScopedEnv> m_runtimeDirEnv;
    std::unique_ptr<RuntimeHost> m_host;
    std::unique_ptr<CoreClient> m_client;
    ContractFakeBackend *m_backend = nullptr;
    ManualClock m_clock{50000, 1750000000000LL};

    AppCore &core() const
    {
        AppCore *c = m_host->inlineRuntime();
        assert(c != nullptr);
        return *c;
    }

    PlayerCore &player() const { return *core().player(); }
    OutputController &output() const { return *core().outputController(); }
    IpcServer &ipc() const { return *core().ipc(); }

    bool drain(CoreClient &client)
    {
        bool done = false;
        client.barrier(client.aliveToken(), [&done] { done = true; });
        return nt::waitFor([&] { return done; }, 5000);
    }

    // ---- I1 + I8 + I12: multi-client reconnect undo, generation fencing, dedup, mismatch, expiry, incarnation ----
    void multiClientReconnectUndoFencingAndDedup()
    {
        const std::string sock = ipc().serverPath();
        const std::string gen = "gen-ipc-1";
        const std::int64_t inc = static_cast<std::int64_t>(core().ipcIncarnation());

        JsonLineClient clientA;
        JsonLineClient clientB;
        JsonLineClient agent1;
        NT_VERIFY(clientA.connectTo(sock));
        NT_VERIFY(clientB.connectTo(sock));
        NT_VERIFY(agent1.connectTo(sock));

        const Json helloA = clientA.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({
                {"client_id", "client-a"},
                {"tier", "interactive"},
                {"require_generation", true},
            })},
        }));
        NT_VERIFY(muzaiten::native::getBool(helloA, "ok"));
        NT_COMPARE(muzaiten::native::getString(helloA, "generation"), gen);
        NT_COMPARE(muzaiten::native::getInt64(helloA, "incarnation"), inc);

        NT_VERIFY(muzaiten::native::getBool(clientB.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({
                {"client_id", "client-b"},
                {"tier", "interactive"},
                {"require_generation", true},
            })},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(agent1.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({
                {"client_id", "agent-1"},
                {"tier", "semantic"},
                {"require_generation", true},
            })},
        })), "ok"));

        // I1: Foreign, empty, and omitted store_generation (when require_generation=true) all refused with zero side effects.
        {
            const Json foreign = clientA.requestReply(Json::object({
                {"command", "queue-append"},
                {"store_generation", "gen-foreign"},
                {"args", Json::object({{"tracks", Json::array({makeTrackJson("Bad", "occ-bad")})}})},
            }));
            NT_VERIFY(!muzaiten::native::getBool(foreign, "ok"));
            NT_COMPARE(muzaiten::native::getString(foreign, "code"), "wrong-generation");

            const Json emptyGen = clientA.requestReply(Json::object({
                {"command", "queue-append"},
                {"store_generation", ""},
                {"args", Json::object({{"tracks", Json::array({makeTrackJson("Bad2", "occ-bad2")})}})},
            }));
            NT_VERIFY(!muzaiten::native::getBool(emptyGen, "ok"));
            NT_COMPARE(muzaiten::native::getString(emptyGen, "code"), "wrong-generation");

            const Json missingGen = clientA.requestReply(Json::object({
                {"command", "queue-append"},
                {"args", Json::object({{"tracks", Json::array({makeTrackJson("Bad3", "occ-bad3")})}})},
            }));
            NT_VERIFY(!muzaiten::native::getBool(missingGen, "ok"));
            NT_COMPARE(muzaiten::native::getString(missingGen, "code"), "wrong-generation");
            NT_COMPARE(player().queue().size(), std::size_t{0});
        }

        // client-a appends track A and disconnects.
        const Json addA = clientA.requestReply(Json::object({
            {"command", "queue-append"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 1},
            {"args", Json::object({{"tracks", Json::array({makeTrackJson("A", "occ-a")})}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(addA, "ok"));
        NT_COMPARE(muzaiten::native::getString(addA, "actor_id"), "client-a");
        clientA.disconnectNow();

        // client-b appends track B; verify foreign typed anchor generation refusal.
        NT_VERIFY(muzaiten::native::getBool(clientB.requestReply(Json::object({
            {"command", "queue-append"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 1},
            {"args", Json::object({{"tracks", Json::array({makeTrackJson("B", "occ-b")})}})},
        })), "ok"));

        const Json foreignRef = clientB.requestReply(Json::object({
            {"command", "queue-move"},
            {"store_generation", gen},
            {"args", Json::object({
                {"occurrences", Json::array({"occ-b"})},
                {"after_occurrence", "occ-a"},
                {"after_occurrence_generation", "gen-other"},
            })},
        }));
        NT_VERIFY(!muzaiten::native::getBool(foreignRef, "ok"));
        NT_COMPARE(muzaiten::native::getString(foreignRef, "code"), "wrong-generation");

        // agent-1 appends track C with command_id=10, then tests I8 dedup replay, payload mismatch, not_after, expiry, and incarnation!
        const Json addCReq = Json::object({
            {"command", "queue-append"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 10},
            {"args", Json::object({{"tracks", Json::array({makeTrackJson("C", "occ-c")})}})},
        });
        const Json addC = agent1.requestReply(addCReq);
        NT_VERIFY(muzaiten::native::getBool(addC, "ok"));
        NT_COMPARE(muzaiten::native::getBool(addC, "deduplicated"), false);
        NT_COMPARE(queueOccurrenceIds(player()), (std::vector<std::string>{"occ-a", "occ-b", "occ-c"}));

        // Exact retry -> deduplicated=true, no duplicate append!
        const Json replayC = agent1.requestReply(addCReq);
        NT_VERIFY(muzaiten::native::getBool(replayC, "ok"));
        NT_COMPARE(muzaiten::native::getBool(replayC, "deduplicated"), true);
        NT_COMPARE(queueOccurrenceIds(player()), (std::vector<std::string>{"occ-a", "occ-b", "occ-c"}));

        // Reused command_id=10 with mutated payload -> idempotency-conflict!
        const Json conflictC = agent1.requestReply(Json::object({
            {"command", "queue-append"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 10},
            {"args", Json::object({{"tracks", Json::array({makeTrackJson("D", "occ-d")})}})},
        }));
        NT_VERIFY(!muzaiten::native::getBool(conflictC, "ok"));
        NT_COMPARE(muzaiten::native::getString(conflictC, "code"), "idempotency-conflict");
        NT_COMPARE(queueOccurrenceIds(player()), (std::vector<std::string>{"occ-a", "occ-b", "occ-c"}));

        // Skewed not_after_ms in the past -> command-expired!
        const Json expiredFreshness = agent1.requestReply(Json::object({
            {"command", "volume"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 11},
            {"not_after_ms", m_clock.nowMs() - 100},
            {"args", Json::object({{"percent", 42}})},
        }));
        NT_VERIFY(!muzaiten::native::getBool(expiredFreshness, "ok"));
        NT_COMPARE(muzaiten::native::getString(expiredFreshness, "code"), "command-expired");

        // Advance ManualClock past dedup window (5000 ms) -> retrying old command_id=10 yields `expired`,
        // distinctly from unseen command_id=12 which executes cleanly!
        m_clock.advanceMs(6000);
        const Json expiredOld = agent1.requestReply(addCReq);
        NT_VERIFY(!muzaiten::native::getBool(expiredOld, "ok"));
        NT_COMPARE(muzaiten::native::getString(expiredOld, "code"), "expired");

        const Json unseenNew = agent1.requestReply(Json::object({
            {"command", "volume"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 12},
            {"args", Json::object({{"percent", 55}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(unseenNew, "ok"));
        NT_COMPARE(muzaiten::native::getBool(unseenNew, "deduplicated"), false);

        // Bump runtime incarnation -> stale incarnation refused with `resync-required`; resync succeeds!
        m_host->bumpIncarnation();
        const std::int64_t newInc = static_cast<std::int64_t>(core().ipcIncarnation());
        NT_VERIFY(newInc > inc);

        const Json staleInc = agent1.requestReply(Json::object({
            {"command", "volume"},
            {"store_generation", gen},
            {"incarnation", inc},
            {"command_id", 13},
            {"args", Json::object({{"percent", 60}})},
        }));
        NT_VERIFY(!muzaiten::native::getBool(staleInc, "ok"));
        NT_COMPARE(muzaiten::native::getString(staleInc, "code"), "resync-required");
        NT_COMPARE(muzaiten::native::getInt64(staleInc, "incarnation"), newInc);

        const Json syncedRes = agent1.requestReply(Json::object({
            {"command", "volume"},
            {"store_generation", gen},
            {"incarnation", newInc},
            {"command_id", 13},
            {"args", Json::object({{"percent", 60}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(syncedRes, "ok"));

        // I12: client-a reconnects on a fresh socket with its persistent client_id and undoes ONLY occ-a!
        JsonLineClient clientAReconnected;
        NT_VERIFY(clientAReconnected.connectTo(sock));
        NT_VERIFY(muzaiten::native::getBool(clientAReconnected.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({
                {"client_id", "client-a"},
                {"tier", "interactive"},
                {"require_generation", true},
            })},
        })), "ok"));

        const Json undoA = clientAReconnected.requestReply(Json::object({
            {"command", "queue-undo"},
            {"store_generation", gen},
            {"incarnation", newInc},
        }));
        NT_VERIFY(muzaiten::native::getBool(undoA, "ok"));
        NT_COMPARE(muzaiten::native::getBool(undoA, "applied"), true);
        NT_COMPARE(queueOccurrenceIds(player()), (std::vector<std::string>{"occ-b", "occ-c"}));

        // Redo restores occ-a without affecting client-b or agent-1 stacks.
        const Json redoA = clientAReconnected.requestReply(Json::object({
            {"command", "queue-redo"},
            {"store_generation", gen},
            {"incarnation", newInc},
        }));
        NT_VERIFY(muzaiten::native::getBool(redoA, "ok"));
        NT_COMPARE(muzaiten::native::getBool(redoA, "applied"), true);
        NT_VERIFY(containsStr(queueOccurrenceIds(player()), "occ-a"));

        // Start playing occ-a -> client-a undo with refuse-if-would-remove-active refuses with stack intact!
        NT_VERIFY(muzaiten::native::getBool(clientAReconnected.requestReply(Json::object({
            {"command", "queue-jump"},
            {"store_generation", gen},
            {"incarnation", newInc},
            {"args", Json::object({{"occurrence", "occ-a"}})},
        })), "ok"));
        NT_COMPARE(player().currentOccurrenceId(), "occ-a");

        const Json conflictUndo = clientAReconnected.requestReply(Json::object({
            {"command", "queue-undo"},
            {"store_generation", gen},
            {"incarnation", newInc},
            {"args", Json::object({{"policy", "refuse-if-would-remove-active"}})},
        }));
        NT_VERIFY(!muzaiten::native::getBool(conflictUndo, "ok"));
        NT_COMPARE(muzaiten::native::getString(conflictUndo, "undo_status"), "conflict");
        NT_VERIFY(muzaiten::native::getInt(conflictUndo, "undo_depth") >= 1);
        NT_VERIFY(containsStr(queueOccurrenceIds(player()), "occ-a"));

        // client-b undoes ONLY occ-b; agent-1 undoes ONLY occ-c.
        NT_VERIFY(muzaiten::native::getBool(clientB.requestReply(Json::object({
            {"command", "queue-undo"},
            {"store_generation", gen},
            {"incarnation", newInc},
        })), "applied"));
        NT_COMPARE(queueOccurrenceIds(player()), (std::vector<std::string>{"occ-a", "occ-c"}));

        NT_VERIFY(muzaiten::native::getBool(agent1.requestReply(Json::object({
            {"command", "queue-undo"},
            {"store_generation", gen},
            {"incarnation", newInc},
        })), "applied"));
        NT_COMPARE(queueOccurrenceIds(player()), (std::vector<std::string>{"occ-a"}));

        // Shared readable queue-history records accountable actors.
        const Json history = clientB.requestReply(Json::object({
            {"command", "queue-history"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(history, "ok"));
        std::unordered_set<std::string> seenActors;
        for (const auto &entry : muzaiten::native::getArrayOrEmpty(history, "entries").asArray()) {
            seenActors.insert(muzaiten::native::getString(entry, "actor_id"));
        }
        NT_VERIFY(seenActors.contains("client-a"));
        NT_VERIFY(seenActors.contains("client-b"));
        NT_VERIFY(seenActors.contains("agent-1"));
    }

    // ---- I4 + I5 + I10: FaultInjectingTransport pages/acks/drops + IPC covering state ahead of milestones ----
    void faultTransportAndCoveringMilestonesOverIpc()
    {
        // I4 / I5: Delayed row pages (Pending -> Ready), out-of-order domain acks, delta drop -> compaction rebase.
        FaultInjectingTransport transport("gen-ipc-1");
        transport.setRowPageLatencyEnabled(true);
        const Track rowTrack = makeLocalTrack("LazyRow", "occ-lazy-1");
        transport.seedRow("occ-lazy-1", rowTrack);

        const auto pendingSlot = transport.fetchRow("occ-lazy-1");
        NT_COMPARE(pendingSlot.state, muzaiten::projections::RowState::Pending);
        NT_VERIFY(pendingSlot.ticket != 0);
        NT_VERIFY(!pendingSlot.track.has_value());

        // Out-of-order domain acks never regress monotonic sequence.
        transport.enqueueDomainAck("queue", 1, 3);
        transport.enqueueDomainAck("queue", 1, 7);
        transport.enqueueDomainAck("queue", 1, 4);
        transport.flushDomainAcksReversed();
        const auto manifest1 = transport.pinManifest();
        NT_VERIFY(manifest1 != nullptr);
        const auto qEntry = manifest1->domain("queue");
        NT_VERIFY(qEntry.has_value());
        NT_COMPARE(qEntry->sequence, std::uint64_t{7});

        // Delta drop triggers rebase-required until compaction rebase acknowledged.
        transport.setDropNextDeltas(1);
        NT_VERIFY(!transport.deliverDelta("catalogue", 1));
        NT_VERIFY(transport.needsRebase("catalogue"));
        transport.triggerCompactionRebase("catalogue", 2);
        const auto manifest2 = transport.pinManifest();
        const auto catEntry = manifest2->domain("catalogue");
        NT_VERIFY(catEntry.has_value());
        NT_COMPARE(catEntry->baseGeneration, std::uint64_t{2});
        transport.acknowledgeRebase("catalogue");
        NT_VERIFY(!transport.needsRebase("catalogue"));

        // I10 over real IPC sockets: covering state delta strictly precedes Executed / Durable / FirstAudible,
        // and unsubscribed paged client receives outcomes + watermarks without blocking on its Pending row page!
        ContractFakeMediaResolver resolver;
        resolver.autoResolve = false;
        resolver.requireAdmission = true;
        resolver.holdAdmissions = true;
        player().setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { player().setMediaResolver(nullptr); });
        m_backend->autoEmitFirstAudio = false;

        const std::string sock = ipc().serverPath();
        const std::string gen = "gen-ipc-1";

        JsonLineClient subClient;
        JsonLineClient pagedClient;
        NT_VERIFY(subClient.connectTo(sock));
        NT_VERIFY(pagedClient.connectTo(sock));

        NT_VERIFY(muzaiten::native::getBool(subClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "sub-1"}, {"tier", "interactive"}})},
        })), "ok"));
        NT_VERIFY(muzaiten::native::getBool(subClient.requestReply(Json::object({
            {"command", "subscribe"},
            {"store_generation", gen},
            {"args", Json::object({{"domains", Json::array({"queue", "playback", "milestones"})}})},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(pagedClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "paged-1"}, {"tier", "semantic"}})},
        })), "ok"));

        // Seed 3 service tracks via IPC.
        std::vector<Json> seedEvents;
        const Json seeded = subClient.requestReply(Json::object({
            {"command", "queue-append"},
            {"store_generation", gen},
            {"command_id", 199},
            {"args", Json::object({{"tracks", Json::array({
                makeServiceTrackJson("svc-1", "occ-svc-1"),
                makeServiceTrackJson("svc-2", "occ-svc-2"),
                makeServiceTrackJson("svc-3", "occ-svc-3"),
            })}})},
        }), &seedEvents);
        NT_VERIFY(muzaiten::native::getBool(seeded, "ok"));
        (void)subClient.drainEvents(10);

        // Start occ-svc-1 over IPC (cold resolve pending).
        std::vector<Json> orderedEvents;
        const Json jumpReply = subClient.requestReply(Json::object({
            {"command", "queue-jump"},
            {"store_generation", gen},
            {"command_id", 200},
            {"args", Json::object({{"occurrence", "occ-svc-1"}})},
        }), &orderedEvents);
        NT_VERIFY(muzaiten::native::getBool(jumpReply, "ok"));
        const std::int64_t wExec = muzaiten::native::getInt64(jumpReply, "effect_watermark");
        const std::string pi1 = muzaiten::native::getString(jumpReply, "play_instance_id");
        NT_VERIFY(wExec > muzaiten::native::getInt64(jumpReply, "at_epoch"));
        NT_VERIFY(!pi1.empty());
        NT_COMPARE(resolver.resolveRequests.size(), std::size_t{1});

        // Verify covering state delta arrived STRICTLY BEFORE Executed milestone on subClient!
        int deltaIdx = -1;
        int execIdx = -1;
        for (int i = 0; i < static_cast<int>(orderedEvents.size()); ++i) {
            const auto &ev = orderedEvents.at(static_cast<std::size_t>(i));
            if (muzaiten::native::getString(ev, "type") == "delta"
                && muzaiten::native::getInt64(ev, "revision") >= wExec && deltaIdx < 0) {
                deltaIdx = i;
            }
            if (muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "executed"
                && muzaiten::native::getInt64(ev, "command_id") == 200 && execIdx < 0) {
                execIdx = i;
            }
        }
        NT_VERIFY2(deltaIdx >= 0 && execIdx > deltaIdx,
                   "Covering delta idx=" + std::to_string(deltaIdx)
                   + " must precede executed milestone idx=" + std::to_string(execIdx));

        // Unsubscribed pagedClient still holds Pending ticket on transport, yet gets immediate status + watermark!
        NT_COMPARE(transport.pendingTicketCount(), 1);
        const Json pagedStatus = pagedClient.requestReply(Json::object({
            {"command", "status"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(pagedStatus, "ok"));
        NT_VERIFY(muzaiten::native::getInt64(pagedStatus, "effect_watermark") >= wExec);
        NT_COMPARE(muzaiten::native::getString(pagedStatus, "play_instance_id"), pi1);
        NT_COMPARE(muzaiten::native::getString(pagedStatus, "play_instance_state"), "pending");

        // Complete resolve + admission -> covering delta precedes Durable milestone!
        std::vector<Json> durableEvents;
        NT_VERIFY(resolver.completeResolve(resolver.resolveRequests.back().id));
        NT_VERIFY(resolver.completeAdmission(0, true));
        NT_VERIFY(subClient.waitForEvent([&](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "durable"
                && muzaiten::native::getString(ev, "play_instance_id") == pi1;
        }, durableEvents));
        int durDelta = -1, durMs = -1;
        std::int64_t durWatermark = 0;
        for (int i = 0; i < static_cast<int>(durableEvents.size()); ++i) {
            const auto &ev = durableEvents.at(static_cast<std::size_t>(i));
            if (muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "durable") {
                durMs = i;
                durWatermark = muzaiten::native::getInt64(ev, "effect_watermark");
                NT_VERIFY(!muzaiten::native::getString(ev, "reporting_session_id").empty());
                break;
            }
        }
        for (int i = 0; i < durMs; ++i) {
            const auto &ev = durableEvents.at(static_cast<std::size_t>(i));
            if (muzaiten::native::getString(ev, "type") == "delta"
                && muzaiten::native::getInt64(ev, "revision") >= durWatermark) {
                durDelta = i;
                break;
            }
        }
        NT_VERIFY(durDelta >= 0 && durMs > durDelta);

        // FirstAudio -> covering delta precedes FirstAudible milestone!
        std::vector<Json> audibleEvents;
        m_backend->emitFirstAudio();
        NT_VERIFY(subClient.waitForEvent([&](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "first-audible"
                && muzaiten::native::getString(ev, "play_instance_id") == pi1;
        }, audibleEvents));
        int audDelta = -1, audMs = -1;
        std::int64_t audWatermark = 0;
        for (int i = 0; i < static_cast<int>(audibleEvents.size()); ++i) {
            const auto &ev = audibleEvents.at(static_cast<std::size_t>(i));
            if (muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "first-audible") {
                audMs = i;
                audWatermark = muzaiten::native::getInt64(ev, "effect_watermark");
                break;
            }
        }
        for (int i = 0; i < audMs; ++i) {
            const auto &ev = audibleEvents.at(static_cast<std::size_t>(i));
            if (muzaiten::native::getString(ev, "type") == "delta"
                && muzaiten::native::getInt64(ev, "revision") >= audWatermark) {
                audDelta = i;
                break;
            }
        }
        NT_VERIFY(audDelta >= 0 && audMs > audDelta);

        // Pending row page still finishes independently (Pending -> Ready).
        NT_VERIFY(transport.completeTicket(pendingSlot.ticket));
        const auto readySlot = transport.fetchRow("occ-lazy-1");
        NT_COMPARE(readySlot.state, muzaiten::projections::RowState::Ready);
        NT_COMPARE(readySlot.track->title, "LazyRow");

        // Superseded & Failed milestones over IPC.
        const Json jump2 = subClient.requestReply(Json::object({
            {"command", "queue-jump"},
            {"store_generation", gen},
            {"command_id", 201},
            {"args", Json::object({{"occurrence", "occ-svc-2"}})},
        }));
        const std::string pi2 = muzaiten::native::getString(jump2, "play_instance_id");
        NT_VERIFY(!pi2.empty());

        std::vector<Json> supEvents;
        const Json jump3 = subClient.requestReply(Json::object({
            {"command", "queue-jump"},
            {"store_generation", gen},
            {"command_id", 202},
            {"args", Json::object({{"occurrence", "occ-svc-3"}})},
        }), &supEvents);
        const std::string pi3 = muzaiten::native::getString(jump3, "play_instance_id");
        NT_VERIFY(!pi3.empty());
        const bool sawSuperseded = std::ranges::any_of(supEvents, [&](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "superseded"
                && muzaiten::native::getString(ev, "play_instance_id") == pi2
                && muzaiten::native::getString(ev, "superseded_by_play_instance_id") == pi3
                && muzaiten::native::getInt64(ev, "superseded_by_command_id") == 202;
        });
        NT_VERIFY(sawSuperseded);

        std::vector<Json> failEvents;
        NT_VERIFY(resolver.failResolve(resolver.resolveRequests.back().id,
                                       {"upstream_unavailable", "Stream unreachable"}));
        NT_VERIFY(subClient.waitForEvent([&](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "milestone"
                && muzaiten::native::getString(ev, "stage") == "failed"
                && muzaiten::native::getString(ev, "play_instance_id") == pi3
                && muzaiten::native::getString(ev, "error_code") == "upstream_unavailable";
        }, failEvents));
    }

    // ---- I13 + I14: Prompt tier authorization, access-tier gating, non-escalation, and canary secret redaction ----
    void promptAuthorizationAccessTiersAndSecretRedaction()
    {
        nt::FakeAudioGraph graph;
        graph.cards = {{42, 3, "alsa_card.dsd", "Reference DAC", true, true}};

        output().setFrontendAvailable(true);
        PlaybackProfile prof;
        prof.mode = "shared";
        prof.deviceId = "alsa_card.dsd";
        prof.device = "hw:3";
        prof.allowResample = false;
        output().initializeProfile(prof);

        player().setPlaybackStartPlanner([](const Track &t) {
            PlayerCore::PlaybackStartPlan plan;
            if (isDsdTrack(t)) {
                plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
                plan.device = "hw:3";
            }
            return plan;
        });

        Track dsd = makeDsdTrack("ipc-sonata", "occ-dsd-ipc");
        player().resetQueue({dsd}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        NT_VERIFY(drain(*m_client));

        const std::uint64_t promptId = output().takeoverRequestId();
        NT_VERIFY(promptId != 0);

        const std::string sock = ipc().serverPath();
        const std::string gen = "gen-ipc-1";

        JsonLineClient semanticAgent;
        JsonLineClient diagClient;
        JsonLineClient nonInteractiveAdmin;
        JsonLineClient interactiveA;
        JsonLineClient interactiveB;
        NT_VERIFY(semanticAgent.connectTo(sock));
        NT_VERIFY(diagClient.connectTo(sock));
        NT_VERIFY(nonInteractiveAdmin.connectTo(sock));
        NT_VERIFY(interactiveA.connectTo(sock));
        NT_VERIFY(interactiveB.connectTo(sock));

        NT_VERIFY(muzaiten::native::getBool(semanticAgent.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "agent-sem"}, {"tier", "semantic"}})},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(diagClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "observer-diag"}, {"tier", "diagnostic"}})},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(nonInteractiveAdmin.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({
                {"client_id", "script-admin"},
                {"tier", "administrative"},
                {"interactive", false},
            })},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(interactiveA.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "desktop-a"}, {"tier", "interactive"}})},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(interactiveB.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "desktop-b"}, {"tier", "interactive"}})},
        })), "ok"));

        // Semantic agent can inspect prompt metadata, but CANNOT answer it or escalate or invoke diagnostic/admin commands!
        const Json pStatus = semanticAgent.requestReply(Json::object({
            {"command", "prompt-status"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(pStatus, "ok"));
        NT_VERIFY(muzaiten::native::getBool(pStatus, "active"));
        NT_COMPARE(muzaiten::native::getInt64(muzaiten::native::getObjectOrEmpty(pStatus, "prompt"), "request_id"),
                   static_cast<std::int64_t>(promptId));

        for (const Json &forbidden : std::vector<Json>{
                 Json::object({{"command", "prompt-resolve"},
                               {"store_generation", gen},
                               {"args", Json::object({{"request_id", static_cast<std::int64_t>(promptId)}, {"accepted", true}})}}),
                 Json::object({{"command", "diagnostic-status"}, {"store_generation", gen}}),
                 Json::object({{"command", "extensions-log"}, {"store_generation", gen}, {"args", Json::object({{"id", "x"}})}}),
                 Json::object({{"command", "extensions-enable"}, {"store_generation", gen}, {"args", Json::object({{"id", "x"}})}}),
                 Json::object({{"command", "portable-prepare"}, {"store_generation", gen}, {"args", Json::object({{"ancestors", 0}})}}),
                 // Attempted connection-level & per-request tier escalation MUST fail!
                 Json::object({{"command", "hello"}, {"args", Json::object({{"tier", "administrative"}})}}),
                 Json::object({{"command", "diagnostic-status"}, {"access_tier", "diagnostic"}, {"store_generation", gen}}),
             }) {
            const Json r = semanticAgent.requestReply(forbidden);
            NT_VERIFY2(!muzaiten::native::getBool(r, "ok"), forbidden.dump());
            NT_COMPARE(muzaiten::native::getString(r, "code"), "unauthorized-tier");
        }
        // Prompt MUST still be open after semantic refusal!
        NT_COMPARE(output().takeoverRequestId(), promptId);

        // Diagnostic client can read diagnostic-status, CANNOT mutate or answer prompts or escalate!
        NT_VERIFY(muzaiten::native::getBool(diagClient.requestReply(Json::object({
            {"command", "diagnostic-status"},
            {"store_generation", gen},
        })), "ok"));

        for (const Json &forbidden : std::vector<Json>{
                 Json::object({{"command", "play"}, {"store_generation", gen}}),
                 Json::object({{"command", "volume"}, {"store_generation", gen}, {"args", Json::object({{"percent", 50}})}}),
                 Json::object({{"command", "prompt-resolve"}, {"store_generation", gen},
                               {"args", Json::object({{"request_id", static_cast<std::int64_t>(promptId)}, {"accepted", true}})}}),
                 Json::object({{"command", "hello"}, {"args", Json::object({{"tier", "semantic"}})}}),
             }) {
            const Json r = diagClient.requestReply(forbidden);
            NT_VERIFY(!muzaiten::native::getBool(r, "ok"));
            NT_COMPARE(muzaiten::native::getString(r, "code"), "unauthorized-tier");
        }
        NT_COMPARE(output().takeoverRequestId(), promptId);

        // Non-interactive admin can read diagnostic-status, CANNOT answer an interactive-only DSD takeover prompt!
        NT_VERIFY(muzaiten::native::getBool(nonInteractiveAdmin.requestReply(Json::object({
            {"command", "diagnostic-status"},
            {"store_generation", gen},
        })), "ok"));
        const Json adminPrompt = nonInteractiveAdmin.requestReply(Json::object({
            {"command", "prompt-resolve"},
            {"store_generation", gen},
            {"args", Json::object({{"request_id", static_cast<std::int64_t>(promptId)}, {"accepted", true}})},
        }));
        NT_VERIFY(!muzaiten::native::getBool(adminPrompt, "ok"));
        NT_COMPARE(muzaiten::native::getString(adminPrompt, "code"), "unauthorized-tier");
        NT_COMPARE(output().takeoverRequestId(), promptId);

        // First authorized interactive client wins!
        const Json winA = interactiveA.requestReply(Json::object({
            {"command", "prompt-resolve"},
            {"store_generation", gen},
            {"args", Json::object({{"request_id", static_cast<std::int64_t>(promptId)}, {"accepted", true}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(winA, "ok"));
        NT_COMPARE(muzaiten::native::getBool(winA, "resolved"), true);
        NT_COMPARE(output().takeoverRequestId(), std::uint64_t{0});

        // Second interactive responder gets already-resolved!
        const Json loseB = interactiveB.requestReply(Json::object({
            {"command", "prompt-resolve"},
            {"store_generation", gen},
            {"args", Json::object({{"request_id", static_cast<std::int64_t>(promptId)}, {"accepted", false}})},
        }));
        NT_VERIFY(!muzaiten::native::getBool(loseB, "ok"));
        NT_COMPARE(muzaiten::native::getString(loseB, "code"), "already-resolved");

        // Verify DesktopControl tier enforcement as well.
        {
            nt::TempDir ctlDir;
            NT_VERIFY(ctlDir.isValid());
            DesktopControl desktopCtl(ctlDir.pathString(), gen);
            NT_VERIFY(desktopCtl.listen());
            const std::string ctlSock = IpcSocket::controlPath(ctlDir.pathString());

            JsonLineClient semCtl;
            JsonLineClient diagCtl;
            NT_VERIFY(semCtl.connectTo(ctlSock));
            NT_VERIFY(diagCtl.connectTo(ctlSock));

            NT_VERIFY(muzaiten::native::getBool(semCtl.requestReply(Json::object({
                {"command", "hello"},
                {"args", Json::object({{"tier", "semantic"}})},
            })), "ok"));
            NT_COMPARE(muzaiten::native::getString(semCtl.requestReply(Json::object({{"command", "startup"}})), "code"),
                       "unauthorized-tier");
            NT_COMPARE(muzaiten::native::getString(semCtl.requestReply(Json::object({{"command", "quit"}})), "code"),
                       "unauthorized-tier");

            NT_VERIFY(muzaiten::native::getBool(diagCtl.requestReply(Json::object({
                {"command", "hello"},
                {"args", Json::object({{"tier", "diagnostic"}})},
            })), "ok"));
            NT_VERIFY(muzaiten::native::getBool(diagCtl.requestReply(Json::object({{"command", "instance"}})), "ok"));
            NT_COMPARE(muzaiten::native::getString(diagCtl.requestReply(Json::object({{"command", "quit"}})), "code"),
                       "unauthorized-tier");
        }

        // ---- I14 Secret redaction scan across ALL canary classes ----
        const std::string canaryOAuth = "ya29.CANARY_OAUTH_TOKEN_MZT_P4_111111";
        const std::string canaryBearer = "CANARY_BEARER_SECRET_MZT_P4_222222";
        const std::string canaryCookie = "CANARY_SAPISID_COOKIE_MZT_P4_333333";
        const std::string canaryApiKey = "CANARY_API_KEY_SECRET_MZT_P4_444444";
        const std::string canarySessionMem = "CANARY_SESSION_MEM_VAL_MZT_P4_555555";
        const std::string canaryVaultPass = "CANARY_VAULT_PASSPHRASE_MZT_P4_666666";
        const std::string canaryProtected = "CANARY_PROTECTED_FIELD_MZT_P4_777777";
        const std::vector<std::string> allCanaries{
            canaryOAuth, canaryBearer, canaryCookie, canaryApiKey,
            canarySessionMem, canaryVaultPass, canaryProtected,
        };

        // Store a real session-memory secret in ExtensionSecrets AND construct a real vault passphrase Sensitive value.
        const std::string rootStd = m_stateRoot->pathString();
        ExtensionSecrets secrets({rootStd}, rootStd, ExtensionSecretBackend::SessionMemory);
        bool putDone = false;
        ExtensionSecrets::Result putRes = ExtensionSecrets::Result::Unavailable;
        secrets.request("test.ext",
                        "fp-1",
                        "conn-1",
                        "oauth", ExtensionSecrets::Operation::Put,
                        canarySessionMem,
                        muzaiten::native::Deadline(5000), [] { return true; },
                        [&](ExtensionSecrets::Result r, std::string_view) { putRes = r; putDone = true; });
        NT_VERIFY(nt::waitFor([&] { return putDone; }, 2000));
        NT_COMPARE(putRes, ExtensionSecrets::Result::Ok);
        const auto vaultPassVal = ExtensionSecrets::passphrase(canaryVaultPass);
        NT_VERIFY(vaultPassVal != nullptr);
        SecretRedactor::ScopedSecret protectedFieldGuard(SecretRedactor::global(), canaryProtected);

        // Inject canaries into TimingHistory (traces) and verify redaction on read + diagnostic-status over IPC.
        TimingHistory::instance().host(9001, 1000, "attempt-canary", "play-request", true);
        TimingHistory::instance().bind(9001, 77, "attempt-canary");
        TimingHistory::instance().helper(77, Json{
            {"correlation", "attempt-canary"},
            {"stage", "helper-trace"},
            {"detail", "Authorization: Bearer " + canaryBearer + "; Cookie: SAPISID=" + canaryCookie
                       + "; api_key=" + canaryApiKey + "; " + canaryOAuth + " " + canarySessionMem
                       + " " + canaryVaultPass + " " + canaryProtected},
            {"access_token", canaryOAuth},
            {"vault_payload", canaryVaultPass},
        });

        diagClient.clearRawLog();
        const Json diagReply = diagClient.requestReply(Json::object({
            {"command", "diagnostic-status"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(diagReply, "ok"));

        // Also send a leaky command name that gets echoed back in an error message!
        (void)nonInteractiveAdmin.requestReply(Json::object({
            {"command", "bad-cmd Authorization: Bearer " + canaryBearer + " " + canarySessionMem},
            {"store_generation", gen},
        }));

        // Dedicated IpcServer whose handler emits EVERY canary class in projections, status, diagnostics, errors, and events!
        nt::TempDir leakDir;
        NT_VERIFY(leakDir.isValid());
        IpcServer leakyServer;
        leakyServer.setHandler([&](const std::string &cmd, const Json &) -> Json {
            if (cmd == "subscribe") {
                leakyServer.setCurrentClientSubscribed(true, {"trace"}, 0);
                return Json{{"subscribed", true}};
            }
            if (cmd == "leak-error") {
                return Json{{"error",
                    "Failed with " + canaryOAuth + " Authorization: Bearer " + canaryBearer
                    + " Cookie: SAPISID=" + canaryCookie + " api_key=" + canaryApiKey
                    + " mem=" + canarySessionMem + " vault=" + canaryVaultPass + " field=" + canaryProtected}};
            }
            return Json{
                {"projection", Json{
                    {"oauth", canaryOAuth},
                    {"header", "Authorization: Bearer " + canaryBearer},
                    {"cookie_line", "Cookie: SAPISID=" + canaryCookie},
                    {"url", "https://user:" + canaryVaultPass + "@api.example/x?api_key=" + canaryApiKey},
                    {"session_memory_value", canarySessionMem},
                    {"keyring_payload", canaryVaultPass},
                    {"input_box", Json{
                        {"protected", true},
                        {"value", canaryProtected},
                        {"text", canaryProtected},
                    }},
                }},
                {"raw_text", "leaked: " + canarySessionMem + " " + canaryVaultPass + " " + canaryProtected},
            };
        });
        const std::string leakSock = leakDir.filePathString("leak.sock");
        NT_VERIFY(leakyServer.listen(leakSock));

        JsonLineClient leakProbe;
        NT_VERIFY(leakProbe.connectTo(leakSock));
        NT_VERIFY(muzaiten::native::getBool(leakProbe.requestReply(Json::object({{"command", "subscribe"}})), "ok"));
        const Json projReply = leakProbe.requestReply(Json::object({{"command", "leak-projection"}}));
        NT_VERIFY(muzaiten::native::getBool(projReply, "ok"));
        const Json errReply = leakProbe.requestReply(Json::object({{"command", "leak-error"}}));
        NT_VERIFY(!muzaiten::native::getBool(errReply, "ok"));
        leakyServer.publishEvent("trace", 1, Json{
            {"type", "trace"},
            {"cookie", canaryCookie},
            {"msg", "event " + canaryOAuth + " " + canarySessionMem + " " + canaryProtected},
        });
        (void)leakProbe.drainEvents(30);

        const std::string combinedWire = diagClient.allRawBytes()
            + nonInteractiveAdmin.allRawBytes()
            + leakProbe.allRawBytes()
            + TimingHistory::instance().playback("attempt-canary", false).dump();
        NT_VERIFY(!combinedWire.empty());
        for (const std::string &canary : allCanaries) {
            NT_VERIFY2(combinedWire.find(canary) == std::string::npos,
                       "Canary secret leaked on wire/trace: " + canary);
        }
        secrets.stop();
    }

    // ---- I15: Bounded per-client offering, stalled socket backpressure, non-blocking playback, external pins ----
    void boundedOfferingStalledSocketAndExternalPins()
    {
        IpcServer::ClientLimits tight;
        tight.maxRequestBytes = 64 * 1024;
        tight.maxOutboundBytes = 8 * 1024;
        tight.maxReadyReplyBytes = 8 * 1024;
        tight.maxPendingDeferredReplies = 4;
        tight.maxDeltaBacklog = 8;
        ipc().setLimits(tight);

        const std::string sock = ipc().serverPath();
        const std::string gen = "gen-ipc-1";

        // Start real audible playback on FakeBackend so we verify playback never blocks on a stalled client.
        Track playing = makeLocalTrack("LiveSong", "occ-live-1");
        player().resetQueue({playing}, 0, -1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, false);
        player().playAt(0);
        NT_VERIFY(drain(*m_client));
        NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);

        // Register an un-reclaimable external pin so diagnostic-status must report it explicitly.
        ipc().registerExternalPin({
            "pin-ext-compaction-1",
            "external-indexer",
            "Pinned base snapshot during external export",
            gen,
            1048576,
            false,
        });

        JsonLineClient slowSub;
        JsonLineClient healthyClient;
        JsonLineClient diagClient;
        NT_VERIFY(slowSub.connectTo(sock));
        NT_VERIFY(healthyClient.connectTo(sock));
        NT_VERIFY(diagClient.connectTo(sock));

        NT_VERIFY(muzaiten::native::getBool(slowSub.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "slow-sub"}, {"tier", "semantic"}})},
        })), "ok"));
        const Json subSlow = slowSub.requestReply(Json::object({
            {"command", "subscribe"},
            {"store_generation", gen},
            {"args", Json::object({{"domains", Json::array({"queue", "playback"})}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(subSlow, "ok"));
        const std::int64_t slowInitialAck = muzaiten::native::getInt64(subSlow, "acknowledged_revision");

        NT_VERIFY(muzaiten::native::getBool(healthyClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "healthy-1"}, {"tier", "interactive"}})},
        })), "ok"));
        NT_VERIFY(muzaiten::native::getBool(healthyClient.requestReply(Json::object({
            {"command", "subscribe"},
            {"store_generation", gen},
            {"args", Json::object({{"domains", Json::array({"queue", "playback"})}})},
        })), "ok"));

        NT_VERIFY(muzaiten::native::getBool(diagClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "diag-1"}, {"tier", "diagnostic"}})},
        })), "ok"));

        // Never read from `slowSub` while flooding 60 updates and checking healthyClient & playback stay unblocked!
        for (int i = 1; i <= 60; ++i) {
            std::vector<Json> healthyEvents;
            const Json rep = healthyClient.requestReply(Json::object({
                {"command", "volume"},
                {"store_generation", gen},
                {"args", Json::object({{"percent", 20 + (i % 70)}})},
            }), &healthyEvents);
            NT_VERIFY(muzaiten::native::getBool(rep, "ok"));
            const std::int64_t wm = muzaiten::native::getInt64(rep, "effect_watermark");
            NT_VERIFY(muzaiten::native::getBool(healthyClient.requestReply(Json::object({
                {"command", "ack"},
                {"store_generation", gen},
                {"args", Json::object({{"revision", wm}})},
            })), "ok"));
            // Playback keeps progressing uninterrupted.
            m_backend->setPosition(i * 500);
            NT_COMPARE(player().playInstanceState(), PlayInstanceState::Audible);
        }
        NT_COMPARE(m_backend->position(), std::int64_t{30000});

        // Diagnostic status reports slow-sub rebase_required, dropped deltas, bounded outbound bytes, slow watermark, and external pin!
        const Json diag = diagClient.requestReply(Json::object({
            {"command", "diagnostic-status"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(diag, "ok"));
        const Json ipcDiag = muzaiten::native::getObjectOrEmpty(diag, "ipc");
        NT_VERIFY(muzaiten::native::getInt(ipcDiag, "slow_clients") >= 1);
        NT_VERIFY(muzaiten::native::getInt64(ipcDiag, "total_dropped_deltas") > 0);
        NT_VERIFY(muzaiten::native::getInt64(ipcDiag, "total_rebase_transitions") >= 1);
        NT_COMPARE(muzaiten::native::getInt64(ipcDiag, "min_acknowledged_revision"), slowInitialAck);

        bool foundSlow = false;
        bool foundHealthy = false;
        for (const auto &c : muzaiten::native::getArrayOrEmpty(ipcDiag, "clients").asArray()) {
            const std::string cid = muzaiten::native::getString(c, "client_id");
            if (cid == "slow-sub") {
                foundSlow = true;
                NT_VERIFY(muzaiten::native::getBool(c, "rebase_required"));
                NT_VERIFY(muzaiten::native::getInt64(c, "dropped_deltas") > 0);
                NT_VERIFY(muzaiten::native::getInt64(c, "outbound_queued_bytes") <= static_cast<std::int64_t>(tight.maxOutboundBytes));
                NT_VERIFY(muzaiten::native::getInt64(c, "peak_outbound_bytes") <= static_cast<std::int64_t>(tight.maxOutboundBytes));
            } else if (cid == "healthy-1") {
                foundHealthy = true;
                NT_VERIFY(!muzaiten::native::getBool(c, "rebase_required"));
                NT_COMPARE(muzaiten::native::getInt64(c, "dropped_deltas"), std::int64_t{0});
            }
        }
        NT_VERIFY(foundSlow && foundHealthy);

        bool foundPin = false;
        for (const auto &pin : muzaiten::native::getArrayOrEmpty(diag, "external_pins").asArray()) {
            if (muzaiten::native::getString(pin, "pin_id") == "pin-ext-compaction-1") {
                foundPin = true;
                NT_COMPARE(muzaiten::native::getBool(pin, "reclaimable"), false);
                NT_COMPARE(muzaiten::native::getInt64(pin, "bytes_held"), std::int64_t{1048576});
            }
        }
        NT_VERIFY(foundPin);

        // Slow client wakes up, drains socket, checks `ack` -> rebase_required=true, then `sync` -> clean rebase recovery!
        (void)slowSub.drainEvents(20);
        const Json slowAck = slowSub.requestReply(Json::object({
            {"command", "ack"},
            {"store_generation", gen},
            {"args", Json::object({{"revision", slowInitialAck}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(slowAck, "ok"));
        NT_VERIFY(muzaiten::native::getBool(slowAck, "rebase_required"));
        NT_VERIFY(muzaiten::native::getInt64(slowAck, "dropped_deltas") > 0);

        const Json slowSync = slowSub.requestReply(Json::object({
            {"command", "sync"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(slowSync, "ok"));
        NT_VERIFY(muzaiten::native::getBool(slowSync, "rebased"));
        NT_COMPARE(muzaiten::native::getBool(slowSync, "rebase_required"), false);

        // After sync, slowSub receives subsequent live deltas again cleanly!
        NT_VERIFY(muzaiten::native::getBool(healthyClient.requestReply(Json::object({
            {"command", "volume"},
            {"store_generation", gen},
            {"args", Json::object({{"percent", 77}})},
        })), "ok"));
        std::vector<Json> recoveredEvents;
        NT_VERIFY(slowSub.waitForEvent([](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "delta";
        }, recoveredEvents));

        // Verify deferred-reply cap & direct-reply outbound overflow eviction on an isolated IpcServer.
        nt::TempDir capDir;
        NT_VERIFY(capDir.isValid());
        IpcServer capServer;
        IpcServer::ClientLimits capLimits;
        capLimits.maxOutboundBytes = 2048;
        capLimits.maxReadyReplyBytes = 2048;
        capLimits.maxPendingDeferredReplies = 2;
        capLimits.maxDeltaBacklog = 4;
        capServer.setLimits(capLimits);

        std::vector<IpcServer::Reply> heldReplies;
        capServer.setHandler([&](const std::string &cmd, const Json &) -> Json {
            if (cmd == "hold") {
                heldReplies.push_back(capServer.deferReply());
                return Json::object();
            }
            if (cmd == "big") {
                return Json{{"blob", std::string(3000, 'A')}};
            }
            return Json{{"pong", true}};
        });
        const std::string capSock = capDir.filePathString("cap.sock");
        NT_VERIFY(capServer.listen(capSock));

        // 1. Pending deferred reply cap refuses 3rd concurrent deferral with `client-backpressure` while sibling stays healthy.
        JsonLineClient holdClient;
        JsonLineClient siblingClient;
        NT_VERIFY(holdClient.connectTo(capSock));
        NT_VERIFY(siblingClient.connectTo(capSock));

        holdClient.sendRaw(Json::object({{"command", "hold"}}));
        holdClient.sendRaw(Json::object({{"command", "hold"}}));
        holdClient.sendRaw(Json::object({{"command", "hold"}}));
        NT_VERIFY(nt::waitFor([&] { return capServer.stats().refusedDeferredReplies >= 1; }, 2000));
        NT_VERIFY(muzaiten::native::getBool(siblingClient.requestReply(Json::object({{"command", "ping"}})), "pong"));
        // Release the 2 valid held replies; 3rd deferral returned empty and its reply in order is client-backpressure.
        NT_COMPARE(heldReplies.size(), std::size_t{3});
        NT_VERIFY(static_cast<bool>(heldReplies[0]));
        NT_VERIFY(static_cast<bool>(heldReplies[1]));
        NT_VERIFY(!static_cast<bool>(heldReplies[2]));
        for (std::size_t i = 0; i < 2; ++i) {
            heldReplies[i](Json{{"released", static_cast<int>(i)}});
        }
        std::vector<Json> holdFrames;
        NT_VERIFY(nt::waitFor([&] {
            holdClient.pumpRead();
            while (true) {
                auto drained = holdClient.drainEvents(0);
                if (drained.empty()) break;
                for (auto &f : drained) holdFrames.push_back(std::move(f));
            }
            return holdFrames.size() >= 3;
        }, 2000));
        NT_COMPARE(muzaiten::native::getString(holdFrames[2], "code"), "client-backpressure");

        // 2. A single legitimate head-of-line reply > maxOutboundBytes succeeds on a healthy empty socket.
        const Json bigOk = siblingClient.requestReply(Json::object({{"command", "big"}}));
        NT_VERIFY(muzaiten::native::getBool(bigOk, "ok"));
        NT_COMPARE(muzaiten::native::getString(bigOk, "blob").size(), std::size_t{3000});
        NT_COMPARE(capServer.stats().evictedSlowClients, std::uint64_t{0});

        // 3. Out-of-order replies queued behind a pending deferral exceeding maxReadyReplyBytes evict ONLY that client.
        JsonLineClient readyOverflowClient;
        NT_VERIFY(readyOverflowClient.connectTo(capSock));
        readyOverflowClient.sendRaw(Json::object({{"command", "hold"}}));
        readyOverflowClient.sendRaw(Json::object({{"command", "big"}}));
        NT_VERIFY(nt::waitFor([&] { return capServer.stats().evictedSlowClients >= 1; }, 2000));
        NT_COMPARE(capServer.stats().lastEvictionReason, "ready-reply-buffer-exceeded");
        NT_VERIFY(muzaiten::native::getBool(siblingClient.requestReply(Json::object({{"command", "ping"}})), "pong"));

        // 4. Stalled unread client saturating kernel + outbound userspace buffer is evicted with outbound-buffer-exceeded.
        const std::uint64_t evictedBeforeFlood = capServer.stats().evictedSlowClients;
        JsonLineClient overflowClient;
        NT_VERIFY(overflowClient.connectTo(capSock));
        for (int i = 0; i < 256; ++i) {
            overflowClient.sendRaw(Json::object({{"command", "big"}}));
        }
        NT_VERIFY(nt::waitFor([&] { return capServer.stats().evictedSlowClients > evictedBeforeFlood; }, 3000));
        NT_COMPARE(capServer.stats().lastEvictionReason, "outbound-buffer-exceeded");
        NT_VERIFY(muzaiten::native::getBool(siblingClient.requestReply(Json::object({{"command", "ping"}})), "pong"));
    }

    // ---- Blocking #1 witness: >maxOutboundBytes queue/sync replies succeed on healthy clients ----
    void largeQueueDefaultLimitsAndSyncRecovery()
    {
        // Verify default production limits (2 MiB outbound / 2 MiB ready-reply caps),
        // then apply a 256 KiB cap to exercise replies exceeding maxOutboundBytes.
        const IpcServer::ClientLimits defaults;
        NT_COMPARE(defaults.maxOutboundBytes, std::ptrdiff_t{2 * 1024 * 1024});
        NT_COMPARE(defaults.maxReadyReplyBytes, std::ptrdiff_t{2 * 1024 * 1024});
        IpcServer::ClientLimits replyCapLimits = defaults;
        replyCapLimits.maxOutboundBytes = 256 * 1024;
        replyCapLimits.maxReadyReplyBytes = 256 * 1024;
        ipc().setLimits(replyCapLimits);

        const std::string sock = ipc().serverPath();
        const std::string gen = "gen-ipc-1";

        JsonLineClient healthy;
        JsonLineClient subClient;
        NT_VERIFY(healthy.connectTo(sock));
        NT_VERIFY(subClient.connectTo(sock));

        NT_VERIFY(muzaiten::native::getBool(healthy.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "healthy-large"}, {"tier", "interactive"}})},
        })), "ok"));

        // Append 2,100 rows in 100-row batches (each request stays under the 64 KiB request cap).
        constexpr int kBatchCount = 21;
        constexpr int kBatchSize = 100;
        constexpr int kTotalRows = kBatchCount * kBatchSize;
        for (int b = 0; b < kBatchCount; ++b) {
            Json batch = Json::array();
            for (int j = 0; j < kBatchSize; ++j) {
                const int idx = b * kBatchSize + j;
                char nameBuf[48];
                std::snprintf(nameBuf, sizeof(nameBuf), "LargeQueueTrack-%04d", idx);
                batch.push_back(makeTrackJson(nameBuf, "occ-large-" + std::to_string(idx)));
            }
            const Json rep = healthy.requestReply(Json::object({
                {"command", "queue-append"},
                {"store_generation", gen},
                {"args", Json::object({{"tracks", std::move(batch)}})},
            }));
            NT_VERIFY2(muzaiten::native::getBool(rep, "ok"), rep.dump());
        }
        NT_COMPARE(player().queue().size(), static_cast<std::size_t>(kTotalRows));

        const std::uint64_t evictedBefore = ipc().stats().evictedSlowClients;

        // `queue` reply exceeds 256 KiB yet succeeds cleanly on a healthy client with 0 evictions.
        healthy.clearRawLog();
        const Json queueRep = healthy.requestReply(Json::object({
            {"command", "queue"},
            {"store_generation", gen},
        }), nullptr, 5000);
        NT_VERIFY(muzaiten::native::getBool(queueRep, "ok"));
        NT_COMPARE(muzaiten::native::getArrayOrEmpty(queueRep, "tracks").size(), static_cast<std::size_t>(kTotalRows));
        const auto queueRawSize = healthy.allRawBytes().size();
        NT_VERIFY2(queueRawSize > replyCapLimits.maxOutboundBytes,
                   "Expected queue reply > " + std::to_string(replyCapLimits.maxOutboundBytes)
                   + " bytes, got " + std::to_string(queueRawSize));
        NT_COMPARE(ipc().stats().evictedSlowClients, evictedBefore);

        // Drive subscribed client into rebase-required, then verify `sync` (>256 KiB) recovers cleanly!
        NT_VERIFY(muzaiten::native::getBool(subClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "large-rebase-sub"}, {"tier", "semantic"}})},
        })), "ok"));
        const Json subRep = subClient.requestReply(Json::object({
            {"command", "subscribe"},
            {"store_generation", gen},
            {"args", Json::object({{"domains", Json::array({"queue", "playback"})}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(subRep, "ok"));
        const std::int64_t subInitialAck = muzaiten::native::getInt64(subRep, "acknowledged_revision");

        // Overflow maxDeltaBacklog (64) without acking so subClient transitions to rebase_required.
        for (int i = 0; i < defaults.maxDeltaBacklog + 16; ++i) {
            NT_VERIFY(muzaiten::native::getBool(healthy.requestReply(Json::object({
                {"command", "volume"},
                {"store_generation", gen},
                {"args", Json::object({{"percent", 20 + (i % 70)}})},
            })), "ok"));
        }
        (void)subClient.drainEvents(20);
        const Json ackRep = subClient.requestReply(Json::object({
            {"command", "ack"},
            {"store_generation", gen},
            {"args", Json::object({{"revision", subInitialAck}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(ackRep, "ok"));
        NT_VERIFY(muzaiten::native::getBool(ackRep, "rebase_required"));

        subClient.clearRawLog();
        const Json syncRep = subClient.requestReply(Json::object({
            {"command", "sync"},
            {"store_generation", gen},
        }), nullptr, 5000);
        NT_VERIFY(muzaiten::native::getBool(syncRep, "ok"));
        NT_VERIFY(muzaiten::native::getBool(syncRep, "rebased"));
        NT_COMPARE(muzaiten::native::getBool(syncRep, "rebase_required"), false);
        NT_COMPARE(muzaiten::native::getArrayOrEmpty(syncRep, "tracks").size(), static_cast<std::size_t>(kTotalRows));
        const auto syncRawSize = subClient.allRawBytes().size();
        NT_VERIFY2(syncRawSize > replyCapLimits.maxOutboundBytes,
                   "Expected sync reply > " + std::to_string(replyCapLimits.maxOutboundBytes)
                   + " bytes, got " + std::to_string(syncRawSize));
        NT_COMPARE(ipc().stats().evictedSlowClients, evictedBefore);

        // Live delta flow resumes after large sync rebase!
        NT_VERIFY(muzaiten::native::getBool(healthy.requestReply(Json::object({
            {"command", "volume"},
            {"store_generation", gen},
            {"args", Json::object({{"percent", 64}})},
        })), "ok"));
        std::vector<Json> resumedEvents;
        NT_VERIFY(subClient.waitForEvent([](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "delta";
        }, resumedEvents));

        // Meanwhile, a stalled unread client pipelining large `queue` replies STILL gets evicted cleanly.
        JsonLineClient stalledClient;
        NT_VERIFY(stalledClient.connectTo(sock));
        for (int i = 0; i < 8; ++i) {
            stalledClient.sendRaw(Json::object({
                {"command", "queue"},
                {"store_generation", gen},
            }));
        }
        NT_VERIFY(nt::waitFor([&] { return ipc().stats().evictedSlowClients > evictedBefore; }, 3000));
        NT_COMPARE(ipc().stats().lastEvictionReason, "outbound-buffer-exceeded");
        NT_VERIFY(muzaiten::native::getBool(healthy.requestReply(Json::object({
            {"command", "status"},
            {"store_generation", gen},
        })), "ok"));
    }

    // ---- Blocking #2 witness: pipelining >32 deferring requests returns client-backpressure with zero side effects ----
    void refusedDeferReplyExecutesZeroSideEffects()
    {
        // 1. IpcServer at default limits (maxPendingDeferredReplies == 32).
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        IpcServer server;
        const int cap = server.limits().maxPendingDeferredReplies;
        NT_COMPARE(cap, 32);

        int executedSideEffects = 0;
        std::vector<IpcServer::Reply> held;
        server.setHandler([&](const std::string &cmd, const Json &args) -> Json {
            if (cmd == "defer-mutate") {
                auto reply = server.deferReply();
                if (!reply) {
                    return Json{{"error", "Deferred reply unavailable"}};
                }
                ++executedSideEffects;
                held.push_back(std::move(reply));
                return Json::object();
            }
            (void)args;
            return Json{{"ok_ping", true}};
        });
        const std::string sock = dir.filePathString("defer.sock");
        NT_VERIFY(server.listen(sock));

        JsonLineClient client;
        NT_VERIFY(client.connectTo(sock));
        constexpr int kTotal = 40;
        for (int i = 0; i < kTotal; ++i) {
            client.sendRaw(Json::object({
                {"command", "defer-mutate"},
                {"args", Json::object({{"seq", i}})},
            }));
        }
        NT_VERIFY(nt::waitFor([&] {
            return static_cast<int>(held.size()) == cap
                && server.stats().refusedDeferredReplies == static_cast<std::uint64_t>(kTotal - cap);
        }, 3000));
        // Requests 33..40 MUST NOT execute any side effects.
        NT_COMPARE(executedSideEffects, cap);

        for (int i = 0; i < static_cast<int>(held.size()); ++i) {
            held[static_cast<std::size_t>(i)](Json{{"seq", i}});
        }
        std::vector<Json> frames;
        NT_VERIFY(nt::waitFor([&] {
            client.pumpRead();
            auto drained = client.drainEvents(0);
            for (auto &f : drained) frames.push_back(std::move(f));
            return static_cast<int>(frames.size()) >= kTotal;
        }, 3000));
        NT_COMPARE(static_cast<int>(frames.size()), kTotal);
        for (int i = 0; i < cap; ++i) {
            const auto &frame = frames[static_cast<std::size_t>(i)];
            NT_VERIFY2(muzaiten::native::getBool(frame, "ok"), std::to_string(i));
            NT_COMPARE(muzaiten::native::getInt(frame, "seq"), i);
        }
        for (int i = cap; i < kTotal; ++i) {
            const auto &frame = frames[static_cast<std::size_t>(i)];
            NT_VERIFY(!muzaiten::native::getBool(frame, "ok"));
            NT_COMPARE(muzaiten::native::getString(frame, "code"), "client-backpressure");
        }
        NT_COMPARE(executedSideEffects, cap);

        // 2. DesktopControl deferring callers (`navigate` wait=true and `quit` wait=true) execute zero side effects on refusal.
        nt::TempDir ctlDir;
        NT_VERIFY(ctlDir.isValid());
        DesktopControl desktopCtl(ctlDir.pathString(), "gen-ipc-1");
        int navigateCalls = 0;
        int shutdownCalls = 0;
        desktopCtl.navigate = [&](const std::string &) {
            ++navigateCalls;
            return false;
        };
        auto shutdownConn = desktopCtl.shutdownRequested.connectScoped([&] { ++shutdownCalls; });
        NT_VERIFY(desktopCtl.listen());

        JsonLineClient ctlClient;
        NT_VERIFY(ctlClient.connectTo(IpcSocket::controlPath(ctlDir.pathString())));
        // Occupy all 32 deferred slots with short-lived `startup` wait requests.
        for (int i = 0; i < cap; ++i) {
            ctlClient.sendRaw(Json::object({
                {"command", "startup"},
                {"args", Json::object({{"wait", "never_stage"}, {"timeout_ms", 120}})},
            }));
        }
        // 33rd and 34th are mutating deferred commands; both must fail with client-backpressure and ZERO side effects!
        ctlClient.sendRaw(Json::object({
            {"command", "navigate"},
            {"args", Json::object({{"target", "queue"}, {"wait", true}, {"timeout_ms", 120}})},
        }));
        ctlClient.sendRaw(Json::object({
            {"command", "quit"},
            {"args", Json::object({{"wait", true}})},
        }));

        std::vector<Json> ctlFrames;
        NT_VERIFY(nt::waitFor([&] {
            ctlClient.pumpRead();
            auto drained = ctlClient.drainEvents(0);
            for (auto &f : drained) ctlFrames.push_back(std::move(f));
            return static_cast<int>(ctlFrames.size()) >= cap + 2;
        }, 3000));
        NT_COMPARE(static_cast<int>(ctlFrames.size()), cap + 2);
        NT_COMPARE(muzaiten::native::getBool(ctlFrames[static_cast<std::size_t>(cap)], "ok"), false);
        NT_COMPARE(muzaiten::native::getString(ctlFrames[static_cast<std::size_t>(cap)], "code"), "client-backpressure");
        NT_COMPARE(muzaiten::native::getBool(ctlFrames[static_cast<std::size_t>(cap + 1)], "ok"), false);
        NT_COMPARE(muzaiten::native::getString(ctlFrames[static_cast<std::size_t>(cap + 1)], "code"), "client-backpressure");
        NT_COMPARE(navigateCalls, 0);
        NT_COMPARE(shutdownCalls, 0);
    }

    // ---- Item #4 witness: global actor/byte bounds + read-only bypass + idle expiry sweep on dedup cache ----
    void dedupCacheGlobalBoundsAndReadOnlyBypass()
    {
        const std::string sock = ipc().serverPath();
        const std::string gen = "gen-ipc-1";
        const std::int64_t inc = static_cast<std::int64_t>(core().ipcIncarnation());

        JsonLineClient diagClient;
        JsonLineClient mutClient;
        NT_VERIFY(diagClient.connectTo(sock));
        NT_VERIFY(mutClient.connectTo(sock));

        NT_VERIFY(muzaiten::native::getBool(diagClient.requestReply(Json::object({
            {"command", "hello"},
            {"args", Json::object({{"client_id", "diag-flood"}, {"tier", "diagnostic"}})},
        })), "ok"));

        // 1. Read-only queries rotating 200 unique actor_ids with command_id MUST NOT allocate dedup windows or bytes!
        const auto beforeReads = core().ipcDedupStats();
        NT_COMPARE(beforeReads.trackedActors, 0);
        NT_COMPARE(beforeReads.totalEntries, 0);
        NT_COMPARE(beforeReads.totalBytes, std::ptrdiff_t{0});
        for (int i = 0; i < 200; ++i) {
            const std::string actor = "diag-actor-" + std::to_string(i);
            const Json rep = diagClient.requestReply(Json::object({
                {"command", (i % 2 == 0) ? "status" : "diagnostic-status"},
                {"actor_id", actor},
                {"command_id", 1},
                {"store_generation", gen},
                {"incarnation", inc},
            }));
            NT_VERIFY(muzaiten::native::getBool(rep, "ok"));
        }
        const auto afterReads = core().ipcDedupStats();
        NT_COMPARE(afterReads.trackedActors, 0);
        NT_COMPARE(afterReads.totalEntries, 0);
        NT_COMPARE(afterReads.totalBytes, std::ptrdiff_t{0});

        // 2. Rotating 550 unique actor_ids on mutating commands stays strictly under default global bounds (128 actors, 2 MiB)!
        constexpr int kRotatedActors = 550;
        for (int i = 0; i < kRotatedActors; ++i) {
            const std::string actor = "mut-actor-" + std::to_string(i);
            const Json rep = mutClient.requestReply(Json::object({
                {"command", "volume"},
                {"actor_id", actor},
                {"command_id", 1},
                {"store_generation", gen},
                {"incarnation", inc},
                {"args", Json::object({{"percent", 20 + (i % 70)}})},
            }));
            NT_VERIFY(muzaiten::native::getBool(rep, "ok"));
            NT_COMPARE(muzaiten::native::getBool(rep, "deduplicated"), false);
        }
        const auto stats = core().ipcDedupStats();
        NT_VERIFY2(stats.trackedActors > 0 && stats.trackedActors <= stats.maxActors,
                   "trackedActors=" + std::to_string(stats.trackedActors)
                   + " maxActors=" + std::to_string(stats.maxActors));
        NT_VERIFY2(stats.totalBytes > 0 && stats.totalBytes <= stats.maxTotalBytes,
                   "totalBytes=" + std::to_string(stats.totalBytes)
                   + " maxTotalBytes=" + std::to_string(stats.maxTotalBytes));

        // Diagnostic status reports matching dedup_cache bounds.
        const Json diag = diagClient.requestReply(Json::object({
            {"command", "diagnostic-status"},
            {"store_generation", gen},
        }));
        NT_VERIFY(muzaiten::native::getBool(diag, "ok"));
        const Json dedupJson = muzaiten::native::getObjectOrEmpty(diag, "dedup_cache");
        NT_COMPARE(muzaiten::native::getInt(dedupJson, "tracked_actors"), stats.trackedActors);
        NT_COMPARE(muzaiten::native::getInt64(dedupJson, "total_bytes"), static_cast<std::int64_t>(stats.totalBytes));

        // Most recent actor still deduplicates cleanly!
        const int lastIdx = kRotatedActors - 1;
        const Json replayLast = mutClient.requestReply(Json::object({
            {"command", "volume"},
            {"actor_id", "mut-actor-" + std::to_string(lastIdx)},
            {"command_id", 1},
            {"store_generation", gen},
            {"incarnation", inc},
            {"args", Json::object({{"percent", 20 + (lastIdx % 70)}})},
        }));
        NT_VERIFY(muzaiten::native::getBool(replayLast, "ok"));
        NT_COMPARE(muzaiten::native::getBool(replayLast, "deduplicated"), true);

        // 3. Advancing clock past dedup window reclaims expired entries even from idle actors that never return!
        m_clock.advanceMs(6000);
        NT_VERIFY(muzaiten::native::getBool(mutClient.requestReply(Json::object({
            {"command", "volume"},
            {"actor_id", "fresh-post-expiry"},
            {"command_id", 1},
            {"store_generation", gen},
            {"incarnation", inc},
            {"args", Json::object({{"percent", 45}})},
        })), "ok"));
        const auto afterSweep = core().ipcDedupStats();
        NT_COMPARE(afterSweep.totalEntries, 1);
        NT_VERIFY(afterSweep.totalBytes < stats.totalBytes);

        // 4. Tight global byte bound evicts globally oldest entries to stay strictly <= maxTotalBytes.
        core().setIpcDedupBounds(128, 4096);
        for (int i = 0; i < 40; ++i) {
            NT_VERIFY(muzaiten::native::getBool(mutClient.requestReply(Json::object({
                {"command", "volume"},
                {"actor_id", "byte-cap-actor-" + std::to_string(i)},
                {"command_id", 1},
                {"store_generation", gen},
                {"incarnation", inc},
                {"args", Json::object({{"percent", 30 + (i % 50)}})},
            })), "ok"));
        }
        const auto tightStats = core().ipcDedupStats();
        NT_VERIFY2(tightStats.totalBytes <= 4096,
                   "totalBytes=" + std::to_string(tightStats.totalBytes) + " exceeded 4096");
    }

    // ---- Item #5 witness: SecretRedactor JSON object key redaction, deep (20-level) JSON preservation, live retention >1024 ----
    void secretRedactorKeysDeepJsonAndLiveRetention()
    {
        SecretRedactor redactor;
        const std::string liveSecret = "CANARY_KEY_SECRET_LIVE_998877";
        const std::string patternBearer = "CANARY_KEY_BEARER_887766";
        const std::string patternOAuth = "ya29.CANARY_KEY_OAUTH_776655";
        SecretRedactor::ScopedSecret guard(redactor, liveSecret);

        // 1. JSON object keys containing registered secrets or credential patterns are scrubbed.
        const Json inputWithSecretKeys{
            {"safe_key", "safe_value"},
            {"prefix_" + liveSecret + "_suffix", "nested_val"},
            {"Authorization: Bearer " + patternBearer, 42},
            {"oauth_" + patternOAuth, Json{
                {"inner_" + liveSecret, "inner_safe"},
            }},
        };
        const Json redactedKeys = redactor.redactJson(inputWithSecretKeys);
        const std::string serializedKeys = redactedKeys.dump();
        NT_VERIFY(serializedKeys.find(liveSecret) == std::string::npos);
        NT_VERIFY(serializedKeys.find(patternBearer) == std::string::npos);
        NT_VERIFY(serializedKeys.find(patternOAuth) == std::string::npos);
        NT_COMPARE(muzaiten::native::getString(redactedKeys, "safe_key"), "safe_value");
        NT_VERIFY(redactedKeys.contains("prefix_[redacted]_suffix"));

        // 2. Deep (20-level) JSON is preserved (not prematurely blanked at ~16 levels), while secrets at depth 20 are redacted.
        Json deepLeaf{
            {"keep", "legitimate-leaf-20"},
            {"leak", "wrapped " + liveSecret},
        };
        Json nested20 = deepLeaf;
        for (int level = 19; level >= 0; --level) {
            nested20 = Json{{"lvl_" + std::to_string(level), std::move(nested20)}};
        }
        const Json redacted20 = redactor.redactJson(nested20);
        Json cursor = redacted20;
        for (int level = 0; level <= 19; ++level) {
            const std::string ks = "lvl_" + std::to_string(level);
            NT_VERIFY2(cursor.contains(ks), "Missing " + ks + " at level " + std::to_string(level));
            NT_VERIFY2(!muzaiten::native::getBool(cursor, "redacted"),
                       "Prematurely blanked at level " + std::to_string(level));
            cursor = muzaiten::native::getObjectOrEmpty(cursor, ks);
        }
        NT_COMPARE(muzaiten::native::getString(cursor, "keep"), "legitimate-leaf-20");
        NT_COMPARE(muzaiten::native::getString(cursor, "leak"), "wrapped [redacted]");
        NT_VERIFY(redacted20.dump().find(liveSecret) == std::string::npos);

        // Excessively deep (36-level) JSON is still bounded cleanly at depth 32.
        Json nested36{{"too_deep", "value"}};
        for (int level = 35; level >= 0; --level) {
            nested36 = Json{{"d_" + std::to_string(level), std::move(nested36)}};
        }
        const Json redacted36 = redactor.redactJson(nested36);
        NT_VERIFY(redacted36.dump().find("too_deep") == std::string::npos);

        // 3. Registering >1,024 live secrets never silently evicts earlier still-live secrets; duplicate handles refcount cleanly.
        SecretRedactor manyRedactor;
        std::vector<SecretRedactor::ScopedSecret> liveGuards;
        constexpr int kSecretCount = 1100;
        liveGuards.reserve(kSecretCount);
        for (int i = 0; i < kSecretCount; ++i) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "LIVE_SECRET_RETENTION_%04d_CANARY", i);
            liveGuards.emplace_back(manyRedactor, std::string_view(buf));
        }
        NT_COMPARE(manyRedactor.registeredCount(), kSecretCount);
        const std::string firstSecret = "LIVE_SECRET_RETENTION_0000_CANARY";
        const std::string lastSecret = "LIVE_SECRET_RETENTION_1099_CANARY";
        NT_COMPARE(manyRedactor.redactString("a=" + firstSecret + " b=" + lastSecret),
                   "a=[redacted] b=[redacted]");

        // Duplicate registration + unregistration keeps original live secret redacted.
        {
            SecretRedactor::ScopedSecret dup(manyRedactor, firstSecret);
            NT_COMPARE(manyRedactor.registeredCount(), kSecretCount + 1);
        }
        NT_COMPARE(manyRedactor.registeredCount(), kSecretCount);
        NT_COMPARE(manyRedactor.redactString(firstSecret), "[redacted]");

        liveGuards.clear();
        NT_COMPARE(manyRedactor.registeredCount(), 0);
        NT_COMPARE(manyRedactor.redactString(firstSecret), firstSecret);
    }

    void secretRedactorKeepsLibraryText()
    {
        SecretRedactor redactor;
        const std::string live = "LIVE_LIBRARY_TEXT_CANARY";
        SecretRedactor::ScopedSecret guard(redactor, live);

        // Titles, names and paths can look like credentials and still name music.
        const Json track{
            {"title", "Basic Instinct"},
            {"album", "Cookie: Invented Mixtape"},
            {"artists", Json::array({"Secret: Society", "Token=Black"})},
            {"parent_dir", "/music/Cookie: Invented Mixtape"},
            {"path", "/music/VA-Dusk-Till-Dawn-Sessions-2004/01.flac"},
            {"albumTitle", "Password: Swordfish"},
        };
        const Json reply{{"tracks", Json::array({track})}, {"paths", Json::array({track.at("path")})}};
        NT_COMPARE(redactor.redactJson(reply).dump(), reply.dump());

        // A live secret, a URL and every other field are still scrubbed.
        const Json scrubbed = redactor.redactJson(Json{
            {"title", "left " + live + " right"},
            {"media_uri", "https://listener:pass@music.example/a?api_key=abc123"},
            {"error", "Authorization: Bearer abcdef123456"},
        });
        NT_COMPARE(scrubbed.at("title").get<std::string>(), std::string("left [redacted] right"));
        NT_COMPARE(scrubbed.at("media_uri").get<std::string>(),
                   std::string("https://[redacted]@music.example/a?api_key=[redacted]"));
        NT_COMPARE(scrubbed.at("error").get<std::string>(), std::string("Authorization: [redacted]"));
    }

    void secretRedactorComprehensivePatternsAndThroughput()
    {
        SecretRedactor redactor;

        // 1. PEM private keys (RSA, EC, generic, multi-block, malformed begin).
        const std::string pemInput =
            "before -----BEGIN RSA PRIVATE KEY-----\nMIIEowIBAAKCAQEAsecret\n-----END RSA PRIVATE KEY----- "
            "mid -----BEGIN PRIVATE KEY-----\nABCD\n-----END PRIVATE KEY----- after";
        NT_COMPARE(redactor.redactString(pemInput),
                   std::string("before [redacted private key] mid [redacted private key] after"));
        const std::string badPem = "-----BEGIN bad_label PRIVATE KEY-----body-----END PRIVATE KEY-----";
        NT_COMPARE(redactor.redactString(badPem), badPem);

        // 2. Authorization / Proxy-Authorization headers (all schemes, raw, icase, hyphen prefix).
        NT_COMPARE(redactor.redactString("Authorization: Bearer abc123456789 extra"),
                   std::string("Authorization: [redacted] extra"));
        NT_COMPARE(redactor.redactString("proxy-authorization: Basic dXNlcjpwYXNz, next=1"),
                   std::string("proxy-authorization: [redacted], next=1"));
        NT_COMPARE(redactor.redactString("Authorization: Digest resp123; realm=x"),
                   std::string("Authorization: [redacted]; realm=x"));
        NT_COMPARE(redactor.redactString("Authorization: OAuth tok999"),
                   std::string("Authorization: [redacted]"));
        NT_COMPARE(redactor.redactString("Authorization: Token mytok"),
                   std::string("Authorization: [redacted]"));
        NT_COMPARE(redactor.redactString("Authorization: custom raw value, tail"),
                   std::string("Authorization: [redacted], tail"));
        NT_COMPARE(redactor.redactString("foo-Authorization: secretVal"),
                   std::string("foo-Authorization: [redacted]"));

        // 3. Standalone Bearer / Basic credentials (>=8 chars redacted, <8 preserved).
        NT_COMPARE(redactor.redactString("header bearer AbCdEf1234567890 done"),
                   std::string("header bearer [redacted] done"));
        NT_COMPARE(redactor.redactString("header Basic 12345678 done"),
                   std::string("header Basic [redacted] done"));
        NT_COMPARE(redactor.redactString("header Bearer short7 done"),
                   std::string("header Bearer short7 done"));
        NT_COMPARE(redactor.redactString("myBearer 1234567890"),
                   std::string("myBearer 1234567890"));

        // 4. Cookie / Set-Cookie headers.
        const std::string cookieRes = redactor.redactString("Set-Cookie: sid=topsecret123; HttpOnly\nnext");
        NT_VERIFY(cookieRes.find("topsecret123") == std::string::npos);
        NT_VERIFY(cookieRes.find("HttpOnly") == std::string::npos);
        NT_VERIFY(cookieRes.find("[redacted]") != std::string::npos);
        NT_VERIFY(cookieRes.ends_with("\nnext"));
        const std::string plainCookieHeader = redactor.redactString("Cookie: a=secret_cookie_val\nline2");
        NT_VERIFY(plainCookieHeader.find("secret_cookie_val") == std::string::npos);
        NT_VERIFY(plainCookieHeader.find("[redacted]") != std::string::npos);
        NT_VERIFY(plainCookieHeader.ends_with("\nline2"));

        // 5. Auth cookie assignments in free text.
        const std::string authCookies =
            "__Secure-3PAPISID=val1; __Secure-3PSID=val2; __Secure-1PSID=val3; "
            "SAPISID=val4; APISID=val5; HSID=val6; SSID=val7; SID=val8; "
            "sessionid=val9; auth_cookie=val10; csrftoken=val11";
        const std::string redactedCookies = redactor.redactString(authCookies);
        NT_COMPARE(redactedCookies,
                   std::string("__Secure-3PAPISID=[redacted]; __Secure-3PSID=[redacted]; __Secure-1PSID=[redacted]; "
                               "SAPISID=[redacted]; APISID=[redacted]; HSID=[redacted]; SSID=[redacted]; SID=[redacted]; "
                               "sessionid=[redacted]; auth_cookie=[redacted]; csrftoken=[redacted]"));

        // 6. Well-known tokens and JWTs (case-sensitive, no word boundary required).
        NT_COMPARE(redactor.redactString("x_ya29.AbCdEf12345_y"), std::string("x_[redacted]"));
        NT_COMPARE(redactor.redactString("key=AIzaSyAbCdEfGhIjKlMnOpQrStUv"), std::string("key=[redacted]"));
        NT_COMPARE(redactor.redactString("ghp_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("gho_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("ghu_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("ghs_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("ghr_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("sk-live_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("sk-test_1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("sk-proj-1234567890abcdef12"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("sk-1234567890abcdef"), std::string("[redacted]"));
        NT_COMPARE(redactor.redactString("eyJ0123456789A.eyJ0123456789B.sig0123456789C"),
                   std::string("[redacted]"));
        // Short / non-matching tokens preserved verbatim.
        NT_COMPARE(redactor.redactString("ya29.short"), std::string("ya29.short"));
        NT_COMPARE(redactor.redactString("sk-short123"), std::string("sk-short123"));
        NT_COMPARE(redactor.redactString("eyJshort.eyJshort.sig"), std::string("eyJshort.eyJshort.sig"));

        // 7. URL userinfo credentials.
        NT_COMPARE(redactor.redactString("https://alice:s3cr3t@music.example.com/stream"),
                   std::string("https://[redacted]@music.example.com/stream"));
        NT_COMPARE(redactor.redactString("wss://u:p@host:8443/ws ftp://a:b@files/x"),
                   std::string("wss://[redacted]@host:8443/ws ftp://[redacted]@files/x"));
        NT_COMPARE(redactor.redactString("https://music.example.com/track/1?a=b"),
                   std::string("https://music.example.com/track/1?a=b"));

        // 8. Secret key/value assignments (quoted, unquoted, query params, word boundaries).
        NT_COMPARE(redactor.redactString("https://api.example/v1?access_token=tok123&page=2"),
                   std::string("https://api.example/v1?access_token=[redacted]&page=2"));
        NT_COMPARE(redactor.redactString(R"(password="my secret pass" passphrase='single secret' x-api-key: rawval)"),
                   std::string("password=[redacted] passphrase=[redacted] x-api-key:[redacted]"));
        NT_COMPARE(redactor.redactString("my_token=keep_safe my-token=hide_me"),
                   std::string("my_token=keep_safe my-token=[redacted]"));

        // 9. Registered live secret in raw, percent-encoded, base64, and base64url forms.
        {
            const std::string live = "p@ss/w+rd?live=99";
            SecretRedactor::ScopedSecret guard(redactor, live);
            NT_COMPARE(redactor.redactString("raw=" + live), std::string("raw=[redacted]"));
            const std::string pct = muzaiten::native::urlEncodeComponent(live);
            NT_COMPARE(redactor.redactString("pct=" + pct), std::string("pct=[redacted]"));
            const std::string b64 = toBase64NoPad(live, false);
            NT_COMPARE(redactor.redactString("b64=" + b64), std::string("b64=[redacted]"));
            const std::string b64u = toBase64NoPad(live, true);
            NT_COMPARE(redactor.redactString("b64u=" + b64u), std::string("b64u=[redacted]"));
        }

        // 10. redactJsonInPlace preserves allowlisted metadata and clean strings, redacts sensitive/protected fields.
        Json doc{
            {"title", "Normal Track Title"},
            {"has_token", true},
            {"secret_storage", "keyring"},
            {"token_count", 3},
            {"prompt_secret", true},
            {"access_token", "must-hide"},
            {"my_custom_secret", "must-hide-2"},
            {"box", Json{{"protected", true}, {"value", "hidden-box"}, {"label", "visible"}}},
        };
        redactor.redactJsonInPlace(doc);
        NT_COMPARE(doc.at("title").get<std::string>(), std::string("Normal Track Title"));
        NT_COMPARE(doc.at("has_token").get<bool>(), true);
        NT_COMPARE(doc.at("secret_storage").get<std::string>(), std::string("keyring"));
        NT_COMPARE(doc.at("token_count").get<int>(), 3);
        NT_COMPARE(doc.at("prompt_secret").get<bool>(), true);
        NT_COMPARE(doc.at("access_token").get<std::string>(), std::string("[redacted]"));
        NT_COMPARE(doc.at("my_custom_secret").get<std::string>(), std::string("[redacted]"));
        NT_COMPARE(doc.at("box").at("value").get<std::string>(), std::string("[redacted]"));
        NT_COMPARE(doc.at("box").at("label").get<std::string>(), std::string("visible"));

        // 11. Throughput benchmark on a 500-track IPC JSON payload.
        Json payload{{"ok", true}, {"revision", 42}, {"tracks", Json::array()}};
        for (int i = 0; i < 500; ++i) {
            payload["tracks"].push_back(Json{
                {"occurrence_id", "occ-" + std::to_string(i)},
                {"path", "/music/Artist Name/Album Title/01 Track Number " + std::to_string(i) + ".flac"},
                {"title", "Track Title " + std::to_string(i)},
                {"artist", "Artist Name"},
                {"album", "Album Title"},
                {"duration_ms", 215000 + i},
                {"rating", 4},
            });
        }
        const auto start = std::chrono::steady_clock::now();
        constexpr int kIterations = 200;
        for (int i = 0; i < kIterations; ++i) {
            redactor.redactJsonInPlace(payload);
        }
        const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        const double usPerPayload = static_cast<double>(elapsedUs) / static_cast<double>(kIterations);
        std::printf("SecretRedactor::redactJsonInPlace 500-track payload: %.2f us/call (%lld us for %d calls)\n",
                    usPerPayload, static_cast<long long>(elapsedUs), kIterations);
        // Sanity ceiling: should be sub-millisecond per 500-track payload (was ~10-50ms with std::regex).
        NT_VERIFY2(usPerPayload < 5000.0,
                   "redactJsonInPlace too slow: " + std::to_string(usPerPayload) + " us/call");
    }
};

NT_MAIN(P4IpcBoundaryTest)
