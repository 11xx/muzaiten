#include "ipc/IpcSocket.h"
#include "ipc/RuntimeIpcClient.h"
#include "native/Json.h"
#include "native/Sockets.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

extern char **environ;

namespace {

using muzaiten::native::Json;

void appendLe16(std::string &out, std::uint16_t v)
{
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8u) & 0xffu));
}

void appendLe32(std::string &out, std::uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8u) & 0xffu));
    out.push_back(static_cast<char>((v >> 16u) & 0xffu));
    out.push_back(static_cast<char>((v >> 24u) & 0xffu));
}

bool writeSilentWav(const std::filesystem::path &path, int durationMs = 4000)
{
    constexpr std::uint32_t sampleRate = 8000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bitsPerSample = 16;
    const std::uint32_t sampleCount = sampleRate * static_cast<std::uint32_t>(durationMs) / 1000;
    const std::uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);

    std::string buf;
    buf.reserve(44 + dataBytes);
    buf.append("RIFF", 4);
    appendLe32(buf, 36 + dataBytes);
    buf.append("WAVEfmt ", 8);
    appendLe32(buf, 16);
    appendLe16(buf, 1);
    appendLe16(buf, channels);
    appendLe32(buf, sampleRate);
    appendLe32(buf, sampleRate * channels * (bitsPerSample / 8));
    appendLe16(buf, static_cast<std::uint16_t>(channels * (bitsPerSample / 8)));
    appendLe16(buf, bitsPerSample);
    buf.append("data", 4);
    appendLe32(buf, dataBytes);
    buf.append(dataBytes, '\0');
    return nt::writeFile(path, buf);
}

std::string trimAscii(std::string_view sv)
{
    std::size_t first = 0;
    while (first < sv.size() && (sv[first] == ' ' || sv[first] == '\t' || sv[first] == '\r' || sv[first] == '\n')) {
        ++first;
    }
    std::size_t last = sv.size();
    while (last > first && (sv[last - 1] == ' ' || sv[last - 1] == '\t' || sv[last - 1] == '\r' || sv[last - 1] == '\n')) {
        --last;
    }
    return std::string(sv.substr(first, last - first));
}

std::string runtimeBinaryPath()
{
    if (const char *fromEnvRaw = std::getenv("MUZAITEN_RUNTIME_BINARY"); fromEnvRaw != nullptr) {
        const std::string fromEnv = trimAscii(fromEnvRaw);
        if (!fromEnv.empty() && nt::fileExists(fromEnv)) {
            return fromEnv;
        }
    }
    const auto adjacent = nt::executableDir() / ".." / "muzaiten-runtime";
    if (nt::fileExists(adjacent)) {
        std::error_code ec;
        const auto abs = std::filesystem::weakly_canonical(adjacent, ec);
        return ec ? adjacent.lexically_normal().string() : abs.string();
    }
    return {};
}

bool inIsolatedTestSession()
{
    const char *home = std::getenv("HOME");
    const char *root = std::getenv("MUZAITEN_STATE_ROOT");
    return home != nullptr && std::string_view(home) == "/tmp/home"
        && root != nullptr && std::string_view(root) == "/tmp/profile";
}

struct IsolatedRuntimeFixture {
    nt::TempDir tempDir;
    std::string homeDir;
    std::string runDir;
    std::string stateRoot;
    std::string stateDir;
    std::string socketPath;
    std::optional<nt::ScopedEnv> runtimeDirEnv;
    nt::AsyncProcess process;

    bool start(const std::string &binary, const std::vector<std::string> &extraArgs = {}, bool startupTiming = false)
    {
        if (!tempDir.isValid() || binary.empty()) {
            return false;
        }
        homeDir = tempDir.filePathString("home");
        runDir = tempDir.filePathString("run");
        stateRoot = tempDir.filePathString("profile");
        stateDir = (tempDir.filePath("profile") / "state").string();
        for (const char *rel : {"home", "run", "profile", "xdg-data", "xdg-state", "xdg-cache", "xdg-config"}) {
            if (!tempDir.mkpath(rel)) {
                return false;
            }
        }
        ::chmod(runDir.c_str(), 0700);

        runtimeDirEnv.emplace("XDG_RUNTIME_DIR", runDir);
        socketPath = IpcSocket::serverPath(stateDir);

        nt::ProcessSpec spec;
        spec.inheritEnvironment = true;
        if (environ != nullptr) {
            for (char **p = environ; *p != nullptr; ++p) {
                const std::string_view entry(*p);
                const std::size_t eq = entry.find('=');
                if (eq == std::string_view::npos) {
                    continue;
                }
                const std::string_view k = entry.substr(0, eq);
                if (k.starts_with("MUZAITEN_") || k.starts_with("XDG_") || k == "HOME") {
                    spec.unsetEnv.emplace_back(k);
                }
            }
        }
        spec.env = {
            {"HOME", homeDir},
            {"XDG_RUNTIME_DIR", runDir},
            {"XDG_DATA_HOME", tempDir.filePathString("xdg-data")},
            {"XDG_STATE_HOME", tempDir.filePathString("xdg-state")},
            {"XDG_CACHE_HOME", tempDir.filePathString("xdg-cache")},
            {"XDG_CONFIG_HOME", tempDir.filePathString("xdg-config")},
            {"MUZAITEN_STATE_ROOT", stateRoot},
            {"MUZAITEN_DEMO_SILENT_AUDIO", "1"},
            {"MUZAITEN_AUDIO_SINK", "fakesink"},
            {"QT_QPA_PLATFORM", "offscreen"},
        };
        if (startupTiming) {
            spec.env.emplace_back("MUZAITEN_STARTUP_TIMING", "1");
        }

        spec.executable = binary;
        spec.args = {"--state-root", stateRoot};
        for (const auto &a : extraArgs) {
            spec.args.push_back(a);
        }
        const auto dbusSession = nt::findExecutable("dbus-run-session");
        if (!inIsolatedTestSession() && dbusSession.has_value()) {
            spec.args.insert(spec.args.begin(), binary);
            spec.args.insert(spec.args.begin(), "--");
            spec.executable = dbusSession->string();
        }

        return process.start(spec) && process.waitForStarted(5000);
    }

    bool waitReady(int timeoutMs = 15000)
    {
        return nt::waitFor([this] {
            if (!process.isRunning()) {
                return false;
            }
            if (!nt::fileExists(socketPath)) {
                return false;
            }
            RuntimeIpcClient probe;
            RuntimeIpcClient::Options opts;
            opts.clientId = "readiness-probe";
            opts.autoSubscribe = false;
            probe.setOptions(opts);
            std::optional<Json> info;
            probe.connectToRuntime(stateDir);
            if (!nt::waitFor([&] { return probe.isReady() || probe.state() == RuntimeIpcClient::State::Disconnected; }, 1000)) {
                return false;
            }
            if (!probe.isReady()) {
                return false;
            }
            probe.requestRuntimeInfo([&](const Json &reply) { info.emplace(reply); });
            if (!nt::waitFor([&] { return info.has_value(); }, 1000)) {
                return false;
            }
            probe.disconnectFromRuntime();
            return muzaiten::native::getBool(*info, "ok")
                && muzaiten::native::getBool(*info, "startup_complete");
        }, timeoutMs);
    }

    void stop()
    {
        if (process.isRunning()) {
            process.terminate(5000);
            if (process.isRunning()) {
                process.kill();
                (void)process.waitForFinished(5000);
            }
        }
        runtimeDirEnv.reset();
    }

    ~IsolatedRuntimeFixture()
    {
        stop();
    }
};

std::optional<Json> waitCommand(RuntimeIpcClient &client,
                                const std::string &command,
                                const Json &args = Json::object(),
                                int timeoutMs = 5000)
{
    std::optional<Json> out;
    if (!client.sendCommand(command, args, [&](const Json &reply) { out.emplace(reply); })) {
        (void)nt::waitFor([&] { return out.has_value(); }, 500);
        return out;
    }
    (void)nt::waitFor([&] { return out.has_value(); }, timeoutMs);
    return out;
}

std::string padInt(int value, int width)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%0*d", width, value);
    return buf;
}

} // namespace

class RuntimeIpcClientTest final {
public:
    NT_SUITE(RuntimeIpcClientTest)
        NT_CASE(unreadableLineFailsWaitingCommandsInsteadOfShiftingReplies)
        NT_CASE(connectHelloSubscribePipeliningAndSlicedViews)
        NT_CASE(disconnectReconnectPreservesI12ActorUndoContinuity)
        NT_CASE(rebaseRequiredTriggersAutomaticSlicedSyncRecovery)
        NT_CASE(lazyGStreamerDefersInitUntilFirstPlayback)
        NT_CASE(repeatShuffleAndHeadlessRaiseSemantics)
    NT_END_SUITE()

    void unreadableLineFailsWaitingCommandsInsteadOfShiftingReplies()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("scripted.sock");
        muzaiten::native::UnixServerSocket server;
        NT_VERIFY2(server.listen(path), server.lastErrorString());

        RuntimeIpcClient::Options opts;
        opts.autoSubscribe = false;
        RuntimeIpcClient client(opts);
        std::vector<std::string> protocolErrors;
        int disconnects = 0;
        client.protocolError.connect([&](const std::string &message) { protocolErrors.push_back(message); });
        client.disconnected.connect([&]() { ++disconnects; });
        client.connectToSocket(path);

        nt::TestSocket peer;
        const int fd = server.acceptNonBlocking();
        NT_VERIFY(fd >= 0);
        peer.adoptFd(fd);
        NT_TRY_VERIFY_WITH_TIMEOUT(peer.canReadLine(), 2000);
        (void)peer.readLine();
        peer.write("{\"ok\":true}\n");
        NT_TRY_VERIFY_WITH_TIMEOUT(client.isReady(), 2000);

        std::vector<std::string> first;
        std::vector<std::string> second;
        const auto remember = [](std::vector<std::string> &into) {
            return [&into](const Json &reply) {
                into.push_back(muzaiten::native::getString(reply, "answer")
                    + muzaiten::native::getString(reply, "code"));
            };
        };
        NT_VERIFY(client.sendCommand("first", Json::object(), remember(first)));
        NT_VERIFY(client.sendCommand("second", Json::object(), remember(second)));
        // The reply to the first command is cut short, the one to the second is whole.
        peer.write("{\"ok\":true,\"answer\":\"fir\n{\"ok\":true,\"answer\":\"second\"}\n");

        NT_TRY_COMPARE_WITH_TIMEOUT(protocolErrors.size(), std::size_t{1}, 2000);
        NT_COMPARE(first, std::vector<std::string>{"protocol-error"});
        NT_COMPARE(second, std::vector<std::string>{"protocol-error"});
        NT_COMPARE(client.pendingCommandCount(), std::size_t{0});
        NT_VERIFY(!client.isConnected());
        NT_COMPARE(disconnects, 1);
    }

    void connectHelloSubscribePipeliningAndSlicedViews()
    {
        const std::string bin = runtimeBinaryPath();
        NT_VERIFY2(!bin.empty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        NT_VERIFY(fx.start(bin));
        NT_VERIFY2(fx.waitReady(), fx.process.readAllStandardError());

        const std::string wav = fx.tempDir.filePathString("tone.wav");
        NT_VERIFY(writeSilentWav(wav, 4000));

        RuntimeIpcClient::Options opts;
        opts.clientId = "qt-client-main";
        opts.actorId = "actor-main";
        opts.accessTier = muzaiten::AccessTier::Administrative;
        opts.autoSubscribe = true;
        opts.subscribeDomains = {"queue", "playback", "milestones"};
        RuntimeIpcClient client(opts);

        std::vector<Json> events;
        client.eventReceived.connect([&](const Json &ev) {
            events.push_back(ev);
        });

        // Queue a command before ready to verify queued-during-handshake flushing.
        std::optional<Json> earlyInfo;
        client.connectToRuntime(fx.stateDir);
        NT_VERIFY(client.requestRuntimeInfo([&](const Json &reply) { earlyInfo.emplace(reply); }));

        NT_TRY_VERIFY_WITH_TIMEOUT(client.isReady(), 5000);
        NT_VERIFY(client.isSubscribed());
        NT_COMPARE(client.clientId(), std::string("qt-client-main"));
        NT_COMPARE(client.actorId(), std::string("actor-main"));
        NT_VERIFY(client.incarnation() >= 1);

        NT_TRY_VERIFY_WITH_TIMEOUT(earlyInfo.has_value(), 5000);
        NT_VERIFY(muzaiten::native::getBool(*earlyInfo, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*earlyInfo, "headless"));
        NT_VERIFY(muzaiten::native::getBool(*earlyInfo, "startup_complete"));

        // Pipelined multi-command batch: 5 x 50 tracks (= 250 rows) + jump to 125.
        std::vector<Json> pipelinedReplies;
        constexpr int kBatches = 5;
        constexpr int kBatchSize = 50;
        for (int b = 0; b < kBatches; ++b) {
            Json batch = Json::array();
            for (int i = 0; i < kBatchSize; ++i) {
                const int idx = b * kBatchSize + i;
                batch.push_back(Json{
                    {"path", wav},
                    {"title", "Track-" + padInt(idx, 3)},
                    {"artist", "ClientArtist"},
                    {"duration_ms", 4000},
                });
            }
            NT_VERIFY(client.sendCommand("queue-append",
                                         Json{{"tracks", batch}},
                                         [&](const Json &reply) { pipelinedReplies.push_back(reply); }));
        }
        NT_VERIFY(client.sendCommand("queue-jump",
                                     Json{{"index", 125}},
                                     [&](const Json &reply) { pipelinedReplies.push_back(reply); }));

        NT_TRY_COMPARE_WITH_TIMEOUT(pipelinedReplies.size(), static_cast<std::size_t>(kBatches + 1), 10000);
        for (const Json &r : pipelinedReplies) {
            NT_VERIFY2(muzaiten::native::getBool(r, "ok"), muzaiten::native::dumpJsonSafe(r));
        }

        // Verify server push events arrived separately without corrupting FIFO replies.
        NT_TRY_VERIFY_WITH_TIMEOUT(!events.empty(), 5000);
        bool sawQueueDelta = false;
        for (const Json &ev : events) {
            NT_VERIFY(!ev.contains("ok"));
            if (muzaiten::native::getString(ev, "type") == "delta"
                && muzaiten::native::getString(ev, "actor_id") == "actor-main") {
                sawQueueDelta = true;
            }
        }
        NT_VERIFY(sawQueueDelta);

        // Sliced queue by offset + limit.
        std::optional<Json> sliceReply;
        NT_VERIFY(client.requestQueueSlice(10, 20, /*aroundCurrent=*/false,
                                           [&](const Json &r) { sliceReply.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(sliceReply.has_value(), 5000);
        NT_VERIFY(muzaiten::native::getBool(*sliceReply, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*sliceReply, "sliced"));
        NT_COMPARE(muzaiten::native::getInt(*sliceReply, "total_count"), 250);
        NT_COMPARE(muzaiten::native::getInt(*sliceReply, "offset"), 10);
        NT_COMPARE(muzaiten::native::getInt(*sliceReply, "limit"), 20);
        NT_VERIFY(muzaiten::native::getBool(*sliceReply, "has_more"));
        const auto sliceTracks = muzaiten::native::getArrayOrEmpty(*sliceReply, "tracks");
        NT_COMPARE(sliceTracks.size(), std::size_t{20});
        NT_COMPARE(muzaiten::native::getInt(sliceTracks.front(), "index"), 10);
        NT_COMPARE(muzaiten::native::getString(sliceTracks.front(), "title"), std::string("Track-010"));
        NT_COMPARE(muzaiten::native::getInt(sliceTracks.back(), "index"), 29);

        // Sliced queue around_current=true (current index = 125 -> offset 115..134).
        std::optional<Json> aroundReply;
        NT_VERIFY(client.requestQueueSlice(0, 20, /*aroundCurrent=*/true,
                                           [&](const Json &r) { aroundReply.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(aroundReply.has_value(), 5000);
        NT_VERIFY(muzaiten::native::getBool(*aroundReply, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*aroundReply, "sliced"));
        NT_COMPARE(muzaiten::native::getInt(*aroundReply, "offset"), 115);
        NT_COMPARE(muzaiten::native::getInt(*aroundReply, "index"), 125);
        NT_COMPARE(muzaiten::native::getArrayOrEmpty(*aroundReply, "tracks").size(), std::size_t{20});

        // Sliced sync around_current=true.
        std::optional<Json> syncReply;
        NT_VERIFY(client.requestSyncSlice(0, 20, /*aroundCurrent=*/true,
                                          [&](const Json &r) { syncReply.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(syncReply.has_value(), 5000);
        NT_VERIFY(muzaiten::native::getBool(*syncReply, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*syncReply, "rebased"));
        NT_VERIFY(muzaiten::native::getBool(*syncReply, "sliced"));
        NT_VERIFY(muzaiten::native::getObject(*syncReply, "status") != nullptr);
        NT_COMPARE(muzaiten::native::getArrayOrEmpty(*syncReply, "tracks").size(), std::size_t{20});

        // Explicit revision ack.
        const std::uint64_t revToAck = client.lastSeenRevision();
        NT_VERIFY(revToAck > 0);
        std::optional<Json> ackReply;
        NT_VERIFY(client.acknowledgeRevision(revToAck, [&](const Json &r) { ackReply.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(ackReply.has_value(), 5000);
        NT_VERIFY(muzaiten::native::getBool(*ackReply, "ok"));
        NT_COMPARE(muzaiten::native::getBool(*ackReply, "rebase_required", true), false);
        NT_VERIFY(client.lastAcknowledgedRevision() >= revToAck);

        // Clean admin shutdown with wait=true.
        std::optional<Json> shutdownReply;
        NT_VERIFY(client.requestRuntimeShutdown(/*wait=*/true, [&](const Json &r) { shutdownReply.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(shutdownReply.has_value(), 10000);
        NT_VERIFY(muzaiten::native::getBool(*shutdownReply, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*shutdownReply, "drained"));
        NT_VERIFY(muzaiten::native::getBool(*shutdownReply, "clean"));
        if (fx.process.isRunning()) {
            NT_VERIFY(fx.process.waitForFinished(10000));
        }
        NT_VERIFY(fx.process.exitedNormally());
        NT_COMPARE(fx.process.exitCode(), 0);
    }

    void disconnectReconnectPreservesI12ActorUndoContinuity()
    {
        const std::string bin = runtimeBinaryPath();
        NT_VERIFY2(!bin.empty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        NT_VERIFY(fx.start(bin));
        NT_VERIFY(fx.waitReady());

        const std::string wav = fx.tempDir.filePathString("undo.wav");
        NT_VERIFY(writeSilentWav(wav, 3000));

        RuntimeIpcClient::Options optsA;
        optsA.clientId = "shell-alpha";
        optsA.actorId = "actor-alpha";
        optsA.accessTier = muzaiten::AccessTier::Interactive;
        RuntimeIpcClient clientA(optsA);

        RuntimeIpcClient::Options optsB;
        optsB.clientId = "shell-beta";
        optsB.actorId = "actor-beta";
        optsB.accessTier = muzaiten::AccessTier::Interactive;
        RuntimeIpcClient clientB(optsB);

        std::vector<Json> eventsB;
        clientB.eventReceived.connect([&](const Json &ev) {
            eventsB.push_back(ev);
        });

        clientA.connectToRuntime(fx.stateDir);
        clientB.connectToRuntime(fx.stateDir);
        NT_TRY_VERIFY_WITH_TIMEOUT(clientA.isReady() && clientB.isReady(), 5000);

        // Non-admin tier must be refused on runtime-shutdown.
        std::optional<Json> refusedShutdown;
        NT_VERIFY(clientA.requestRuntimeShutdown(false, [&](const Json &r) { refusedShutdown.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(refusedShutdown.has_value(), 5000);
        NT_COMPARE(muzaiten::native::getBool(*refusedShutdown, "ok", true), false);
        NT_COMPARE(muzaiten::native::getString(*refusedShutdown, "code"), std::string("unauthorized-tier"));

        // Seed base track, then clientA appends AlphaSong and clientB appends BetaSong.
        const auto addA = waitCommand(clientA, "queue-append", Json{{"tracks", Json::array({
            Json{{"path", wav}, {"title", "AlphaSong"}, {"duration_ms", 3000}}
        })}});
        NT_VERIFY(addA && muzaiten::native::getBool(*addA, "ok"));

        const auto addB = waitCommand(clientB, "queue-append", Json{{"tracks", Json::array({
            Json{{"path", wav}, {"title", "BetaSong"}, {"duration_ms", 3000}}
        })}});
        NT_VERIFY(addB && muzaiten::native::getBool(*addB, "ok"));

        NT_TRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(eventsB, [](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "delta"
                && muzaiten::native::getString(ev, "actor_id") == "actor-alpha";
        }), 5000);

        // Disconnect clientA completely, then reconnect preserving persistent (client_id, actor_id).
        int disconnectedCount = 0;
        clientA.disconnected.connect([&]() { ++disconnectedCount; });
        clientA.disconnectFromRuntime();
        NT_COMPARE(clientA.state(), RuntimeIpcClient::State::Disconnected);
        NT_COMPARE(disconnectedCount, 1);
        NT_COMPARE(clientA.clientId(), std::string("shell-alpha"));
        NT_COMPARE(clientA.actorId(), std::string("actor-alpha"));

        NT_VERIFY(clientA.reconnect());
        NT_TRY_VERIFY_WITH_TIMEOUT(clientA.isReady(), 5000);
        NT_COMPARE(clientA.clientId(), std::string("shell-alpha"));
        NT_COMPARE(clientA.actorId(), std::string("actor-alpha"));
        NT_VERIFY(clientA.isSubscribed());

        // Reconnected clientA undoes ONLY its own edit (AlphaSong), leaving BetaSong intact (I12).
        const auto undoA = waitCommand(clientA, "queue-undo");
        NT_VERIFY(undoA && muzaiten::native::getBool(*undoA, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*undoA, "applied"));

        std::optional<Json> afterUndoA;
        NT_VERIFY(clientB.requestQueueSlice(0, 50, false, [&](const Json &r) { afterUndoA.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(afterUndoA.has_value(), 5000);
        const auto remainingA = muzaiten::native::getArrayOrEmpty(*afterUndoA, "tracks");
        NT_COMPARE(remainingA.size(), std::size_t{1});
        NT_COMPARE(muzaiten::native::getString(remainingA.front(), "title"), std::string("BetaSong"));

        // clientB undoes its own edit (BetaSong).
        const auto undoB = waitCommand(clientB, "queue-undo");
        NT_VERIFY(undoB && muzaiten::native::getBool(*undoB, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*undoB, "applied"));

        std::optional<Json> afterUndoB;
        NT_VERIFY(clientA.requestQueueSlice(0, 50, false, [&](const Json &r) { afterUndoB.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(afterUndoB.has_value(), 5000);
        NT_COMPARE(muzaiten::native::getInt(*afterUndoB, "total_count"), 0);
    }

    void rebaseRequiredTriggersAutomaticSlicedSyncRecovery()
    {
        const std::string bin = runtimeBinaryPath();
        NT_VERIFY2(!bin.empty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        NT_VERIFY(fx.start(bin));
        NT_VERIFY(fx.waitReady());

        const std::string wav = fx.tempDir.filePathString("rebase.wav");
        NT_VERIFY(writeSilentWav(wav, 2000));

        RuntimeIpcClient::Options writerOpts;
        writerOpts.clientId = "writer-cli";
        writerOpts.accessTier = muzaiten::AccessTier::Administrative;
        writerOpts.autoSubscribe = false;
        RuntimeIpcClient writer(writerOpts);

        RuntimeIpcClient::Options slowOpts;
        slowOpts.clientId = "slow-subscriber";
        slowOpts.actorId = "slow-subscriber";
        slowOpts.accessTier = muzaiten::AccessTier::Interactive;
        slowOpts.autoSubscribe = true;
        slowOpts.subscribeDomains = {"queue", "playback", "milestones"};
        slowOpts.autoAckEvents = false;
        slowOpts.autoRebaseOnRequired = true;
        slowOpts.rebaseSliceLimit = 15;
        slowOpts.rebaseSliceAroundCurrent = true;
        RuntimeIpcClient slowClient(slowOpts);

        writer.connectToRuntime(fx.stateDir);
        slowClient.connectToRuntime(fx.stateDir);
        NT_TRY_VERIFY_WITH_TIMEOUT(writer.isReady() && slowClient.isReady(), 5000);

        // Seed 40 queue rows so the automatic rebase sync returns a 15-row slice.
        Json rows = Json::array();
        for (int i = 0; i < 40; ++i) {
            rows.push_back(Json{
                {"path", wav},
                {"title", "Rebase-" + padInt(i, 2)},
                {"duration_ms", 2000},
            });
        }
        const auto seeded = waitCommand(writer, "queue-append", Json{{"tracks", rows}});
        NT_VERIFY(seeded && muzaiten::native::getBool(*seeded, "ok"));

        int rebaseReqCount = 0;
        slowClient.rebaseRequired.connect([&](std::uint64_t, std::uint64_t, std::uint64_t) { ++rebaseReqCount; });
        std::optional<Json> rebasedSync;
        slowClient.rebased.connect([&](const Json &reply) {
            rebasedSync.emplace(reply);
        });

        // Drive enough mutations without acks to exceed the server's configured max_delta_backlog.
        const auto diag = waitCommand(writer, "ipc-diagnostics");
        NT_VERIFY(diag && muzaiten::native::getBool(*diag, "ok"));
        const int maxBacklog = muzaiten::native::getInt(
            muzaiten::native::getObjectOrEmpty(muzaiten::native::getObjectOrEmpty(*diag, "ipc"), "limits"),
            "max_delta_backlog", 64);
        const int mutationBurst = std::max(45, maxBacklog);
        int completedWrites = 0;
        for (int i = 0; i < mutationBurst; ++i) {
            NT_VERIFY(writer.sendCommand("volume",
                                         Json{{"percent", 20 + (i % 60)}},
                                         [&](const Json &r) {
                                             if (muzaiten::native::getBool(r, "ok")) {
                                                 ++completedWrites;
                                             }
                                         }));
        }
        NT_TRY_COMPARE_WITH_TIMEOUT(completedWrites, mutationBurst, 15000);

        // Slow client must emit rebaseRequired AND automatically recover via sliced sync.
        NT_TRY_VERIFY_WITH_TIMEOUT(rebaseReqCount >= 1, 10000);
        NT_TRY_VERIFY_WITH_TIMEOUT(rebasedSync.has_value(), 10000);
        NT_VERIFY(muzaiten::native::getBool(*rebasedSync, "ok"));
        NT_VERIFY(muzaiten::native::getBool(*rebasedSync, "rebased"));
        NT_COMPARE(muzaiten::native::getBool(*rebasedSync, "rebase_required", true), false);
        NT_VERIFY(muzaiten::native::getInt64(*rebasedSync, "dropped_deltas", 0) >= 1);
        NT_VERIFY(muzaiten::native::getBool(*rebasedSync, "sliced"));
        NT_COMPARE(muzaiten::native::getInt(*rebasedSync, "total_count"), 40);
        NT_COMPARE(muzaiten::native::getInt(*rebasedSync, "limit"), 15);
        NT_COMPARE(muzaiten::native::getArrayOrEmpty(*rebasedSync, "tracks").size(), std::size_t{15});

        // Confirm live events resume flowing cleanly after automatic rebase recovery.
        std::vector<Json> postRebaseEvents;
        slowClient.eventReceived.connect([&](const Json &ev) {
            postRebaseEvents.push_back(ev);
        });
        const auto postMut = waitCommand(writer, "volume", Json{{"percent", 77}});
        NT_VERIFY(postMut && muzaiten::native::getBool(*postMut, "ok"));
        const auto targetWm = static_cast<std::uint64_t>(muzaiten::native::getInt64(*postMut, "effect_watermark", 0));
        NT_TRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(postRebaseEvents, [targetWm](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "delta"
                && static_cast<std::uint64_t>(muzaiten::native::getInt64(ev, "revision", 0)) >= targetWm;
        }), 5000);
    }

    void lazyGStreamerDefersInitUntilFirstPlayback()
    {
        const std::string bin = runtimeBinaryPath();
        NT_VERIFY2(!bin.empty(), "MUZAITEN_RUNTIME_BINARY not found");

        // 1. Verify --startup-probe reaches runtime_ready WITHOUT gst_init_start or runtime_gst_wait.
        {
            IsolatedRuntimeFixture probeFx;
            NT_VERIFY(probeFx.start(bin, {"--startup-probe"}, /*startupTiming=*/true));
            NT_VERIFY2(probeFx.process.waitForFinished(30000), probeFx.process.readAllStandardError());
            NT_COMPARE(probeFx.process.exitCode(), 0);
            const auto reportOpt = muzaiten::native::parseJsonObject(trimAscii(probeFx.process.readAllStandardOutput()));
            NT_VERIFY(reportOpt.has_value());
            const Json &report = *reportOpt;
            NT_VERIFY(muzaiten::native::getBool(report, "ok"));
            bool sawRuntimeReady = false;
            bool sawGstInit = false;
            bool sawGstWait = false;
            for (const Json &v : muzaiten::native::getArrayOrEmpty(report, "phases")) {
                const std::string phase = muzaiten::native::getString(v, "phase");
                if (phase == "runtime_ready") {
                    sawRuntimeReady = true;
                }
                if (phase == "gst_init_start" || phase == "gst_init_done") {
                    sawGstInit = true;
                }
                if (phase == "runtime_gst_wait") {
                    sawGstWait = true;
                }
            }
            NT_VERIFY(sawRuntimeReady);
            NT_VERIFY2(!sawGstWait, "Headless runtime must not block startup on GStreamerInit");
            NT_VERIFY2(!sawGstInit, "Cold headless startup must not run gst_init before playback");
        }

        // 2. Verify first playback lazily initializes GStreamer and reaches playing state.
        IsolatedRuntimeFixture fx;
        NT_VERIFY(fx.start(bin));
        NT_VERIFY(fx.waitReady());

        const std::string wav = fx.tempDir.filePathString("lazy-play.wav");
        NT_VERIFY(writeSilentWav(wav, 6000));

        RuntimeIpcClient::Options opts;
        opts.clientId = "lazy-play-client";
        opts.accessTier = muzaiten::AccessTier::Administrative;
        RuntimeIpcClient client(opts);
        client.connectToRuntime(fx.stateDir);
        NT_TRY_VERIFY_WITH_TIMEOUT(client.isReady(), 5000);

        const auto playRep = waitCommand(client, "play-file", Json{{"path", wav}});
        NT_VERIFY(playRep && muzaiten::native::getBool(*playRep, "ok"));

        bool playing = false;
        Json lastStatus = Json::object();
        for (int attempt = 0; attempt < 80; ++attempt) {
            const auto st = waitCommand(client, "status", Json::object(), 2000);
            if (st) {
                lastStatus = *st;
                if (muzaiten::native::getBool(*st, "ok")
                    && muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(*st, "playback"), "state") == "playing") {
                    playing = true;
                    break;
                }
            }
            NT_WAIT(50);
        }
        NT_VERIFY2(playing, muzaiten::native::dumpJsonSafe(lastStatus));
    }

    void repeatShuffleAndHeadlessRaiseSemantics()
    {
        const std::string bin = runtimeBinaryPath();
        NT_VERIFY2(!bin.empty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        NT_VERIFY(fx.start(bin));
        NT_VERIFY(fx.waitReady());

        RuntimeIpcClient::Options adminOpts;
        adminOpts.clientId = "repeat-shuffle-admin";
        adminOpts.accessTier = muzaiten::AccessTier::Administrative;
        adminOpts.autoSubscribe = true;
        adminOpts.autoAckEvents = true;
        RuntimeIpcClient admin(adminOpts);
        admin.connectToRuntime(fx.stateDir);
        NT_TRY_VERIFY_WITH_TIMEOUT(admin.isReady(), 5000);

        std::vector<Json> events;
        admin.eventReceived.connect([&](const Json &ev) {
            events.push_back(ev);
        });

        // 1. Headless raise returns coded error headless-runtime instead of pretending a window was raised.
        const auto raiseRep = waitCommand(admin, "raise");
        NT_VERIFY(raiseRep.has_value());
        NT_COMPARE(muzaiten::native::getBool(*raiseRep, "ok"), false);
        NT_COMPARE(muzaiten::native::getString(*raiseRep, "code"), std::string("headless-runtime"));

        // 2. Valid repeat and shuffle modes update status and publish playback deltas.
        for (const std::string &mode : {std::string("one"), std::string("all"), std::string("off")}) {
            std::optional<Json> rep;
            NT_VERIFY(admin.setRepeatMode(mode, [&](const Json &r) { rep.emplace(r); }));
            NT_TRY_VERIFY_WITH_TIMEOUT(rep.has_value(), 5000);
            NT_VERIFY(muzaiten::native::getBool(*rep, "ok"));
            NT_COMPARE(
                muzaiten::native::getString(
                    muzaiten::native::getObjectOrEmpty(muzaiten::native::getObjectOrEmpty(*rep, "status"), "playback"),
                    "repeat"),
                mode);
        }
        for (const std::string &mode : {std::string("queue"), std::string("library"), std::string("radio"), std::string("off")}) {
            std::optional<Json> rep;
            NT_VERIFY(admin.setShuffleMode(mode, [&](const Json &r) { rep.emplace(r); }));
            NT_TRY_VERIFY_WITH_TIMEOUT(rep.has_value(), 5000);
            NT_VERIFY(muzaiten::native::getBool(*rep, "ok"));
            NT_COMPARE(
                muzaiten::native::getString(
                    muzaiten::native::getObjectOrEmpty(muzaiten::native::getObjectOrEmpty(*rep, "status"), "playback"),
                    "shuffle"),
                mode);
        }
        NT_TRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(events, [](const Json &ev) {
            return muzaiten::native::getString(ev, "type") == "delta"
                && muzaiten::native::getString(ev, "domain") == "playback";
        }), 5000);

        // 3. Invalid repeat and shuffle modes fail with coded error invalid-mode.
        {
            std::optional<Json> badRepeat;
            NT_VERIFY(admin.setRepeatMode("bogus", [&](const Json &r) { badRepeat.emplace(r); }));
            NT_TRY_VERIFY_WITH_TIMEOUT(badRepeat.has_value(), 5000);
            NT_COMPARE(muzaiten::native::getBool(*badRepeat, "ok"), false);
            NT_COMPARE(muzaiten::native::getString(*badRepeat, "code"), std::string("invalid-mode"));

            std::optional<Json> badShuffle;
            NT_VERIFY(admin.setShuffleMode("bogus", [&](const Json &r) { badShuffle.emplace(r); }));
            NT_TRY_VERIFY_WITH_TIMEOUT(badShuffle.has_value(), 5000);
            NT_COMPARE(muzaiten::native::getBool(*badShuffle, "ok"), false);
            NT_COMPARE(muzaiten::native::getString(*badShuffle, "code"), std::string("invalid-mode"));
        }

        // 4. Diagnostic-tier client is denied repeat and shuffle writes.
        RuntimeIpcClient::Options diagOpts;
        diagOpts.clientId = "repeat-shuffle-diag";
        diagOpts.accessTier = muzaiten::AccessTier::Diagnostic;
        diagOpts.autoSubscribe = false;
        RuntimeIpcClient diag(diagOpts);
        diag.connectToRuntime(fx.stateDir);
        NT_TRY_VERIFY_WITH_TIMEOUT(diag.isReady(), 5000);

        std::optional<Json> deniedRepeat;
        NT_VERIFY(diag.setRepeatMode("one", [&](const Json &r) { deniedRepeat.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(deniedRepeat.has_value(), 5000);
        NT_COMPARE(muzaiten::native::getBool(*deniedRepeat, "ok"), false);
        NT_COMPARE(muzaiten::native::getString(*deniedRepeat, "code"), std::string("unauthorized-tier"));

        std::optional<Json> deniedShuffle;
        NT_VERIFY(diag.setShuffleMode("queue", [&](const Json &r) { deniedShuffle.emplace(r); }));
        NT_TRY_VERIFY_WITH_TIMEOUT(deniedShuffle.has_value(), 5000);
        NT_COMPARE(muzaiten::native::getBool(*deniedShuffle, "ok"), false);
        NT_COMPARE(muzaiten::native::getString(*deniedShuffle, "code"), std::string("unauthorized-tier"));
    }
};

NT_MAIN(RuntimeIpcClientTest)
