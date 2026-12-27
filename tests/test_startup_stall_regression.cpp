#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/StartupTiming.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#define private public
#include "extensions/ExtensionHost.h"
#undef private
#include "extensions/ServiceRouting.h"
#include "ipc/IpcSocket.h"
#include "ipc/RuntimeIpcClient.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/CoreClient.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <vector>

extern char **environ;

namespace {

class StubPlaybackBackend final : public PlaybackBackend {
public:
    StubPlaybackBackend() = default;
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &) override {}
    void loadPaused(const std::string &) override {}
    void prepareNext(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 0; }
};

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

bool writeSilentWav(const std::filesystem::path &path, int durationMs = 3000)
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

} // namespace

class StartupStallRegressionTest final {
public:
    NT_SUITE(StartupStallRegressionTest)
        NT_CASE(unchangedBeginApprovalChecksSuppressesDuplicateRefreshAndCmd1AdmitsPromptly)
        NT_CASE(liveHeadlessRuntimeAdmitsImmediateCmd1Promptly)
        NT_CASE(transportDuringFirstPlayback)
        NT_CASE(lazyGStreamerBackendInitializesOnFirstPlayback)
    NT_END_SUITE()

    // Verifies Wave A1 #4 regression guard:
    // 1. Startup beginApprovalChecks() does not trigger eager or duplicate refreshCoreSnapshots().
    // 2. Repeated unchanged beginApprovalChecks() / serviceRoutingChanged suppresses redundant
    //    emissions in ExtensionHost, AppCore, CoreClient, and QueueSession.
    // 3. Genuine routing updates (setServiceRoute / extension enable) still propagate and refresh.
    // 4. cmd_1 arriving immediately after runtime_ready admits without a snapshot-reload stall.
    void unchangedBeginApprovalChecksSuppressesDuplicateRefreshAndCmd1AdmitsPromptly()
    {
        using namespace muzaiten::domain;

        nt::TempDir tempDir;
        NT_VERIFY(tempDir.isValid());
        nt::ScopedEnv stateRootEnv("MUZAITEN_STATE_ROOT", tempDir.pathString());

        // Initialize a clean Core + History pair and seed saved queues.
        const auto profile = AppPaths::resolveProfile();
        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(profile, gen);
        NT_VERIFY(pair.has_value());
        {
            std::optional<CoreResult<void>> opened;
            DomainCoordinator coord(*pair, DomainOpen::InitializePair, [&](CoreResult<void> res) {
                opened = std::move(res);
            });
            NT_TRY_VERIFY_WITH_TIMEOUT(opened.has_value(), 10000);
            NT_VERIFY(opened->has_value());
            bool closed = false;
            coord.close([&] { closed = true; });
            NT_TRY_VERIFY_WITH_TIMEOUT(closed, 5000);
        }

        // First boot: save two queues into Core so the second boot starts with persisted saved queues.
        {
            RuntimeHost seedHost(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
                return new StubPlaybackBackend();
            });
            CoreClient seedClient(seedHost, "seed-client");
            seedHost.start(StoreGeneration::select(), gen);
            NT_TRY_VERIFY_WITH_TIMEOUT(seedClient.isReady(), 10000);

            auto *core = seedHost.inlineRuntime();
            NT_VERIFY(core != nullptr);
            std::vector<Track> localTracks;
            for (int i = 0; i < 40; ++i) {
                Track t;
                t.path = "/music/local-" + std::to_string(i) + ".flac";
                t.title = "Local " + std::to_string(i);
                t.artistName = "Local Artist";
                t.durationMs = 180000;
                t.mpdCatalogue = true;
                localTracks.push_back(std::move(t));
            }
            core->player()->resetQueue(localTracks, 0, 1);
            core->queueSession()->saveCurrentQueueAs("Local Saved A");
            core->queueSession()->saveCurrentQueueAs("Local Saved B");

            bool flushed = false;
            core->queueSession()->flushCoreQueue([&](bool ok) { flushed = ok; });
            NT_TRY_VERIFY_WITH_TIMEOUT(flushed, 5000);

            bool stopped = false;
            auto stopConn = seedHost.stopped.connectScoped([&](bool) { stopped = true; });
            seedHost.shutdown(std::chrono::milliseconds(5000));
            NT_TRY_VERIFY_WITH_TIMEOUT(stopped, 6000);
        }

        // Second boot: verify zero startup refreshCoreSnapshots(), immediate cmd_1 promptness,
        // and suppression of redundant beginApprovalChecks() emissions while preserving genuine changes.
        RuntimeHost host(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
            return new StubPlaybackBackend();
        });
        CoreClient client(host, "stall-witness");

        std::string startupErr;
        auto failConn = host.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
            startupErr = r.summary();
        });
        host.start(StoreGeneration::select(), gen);
        NT_TRY_VERIFY_WITH_TIMEOUT(client.isReady() || !startupErr.empty(), 10000);
        NT_VERIFY2(client.isReady(), startupErr);

        // Immediate cmd_1 right after runtime_ready must admit promptly without a snapshot stall.
        std::optional<CommandReply> cmd1Reply;
        const auto cmd1Start = std::chrono::steady_clock::now();
        const Async::RequestId reqId = client.post(::CoreCommand{
            .kind = ::CoreCommand::Kind::SetVolume,
            .number = 68,
        });
        auto cmd1Conn = client.commandFinished.connectScoped([&](const CommandReply &r) {
            if (r.request == reqId) {
                cmd1Reply = r;
            }
        });
        NT_TRY_VERIFY_WITH_TIMEOUT(cmd1Reply.has_value(), 2000);
        cmd1Conn.disconnect();
        const auto cmd1Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - cmd1Start).count();
        NT_COMPARE(cmd1Reply->status, Async::Status::Ok);
        NT_VERIFY2(cmd1Ms < 50, "cmd_1 stalled at " + std::to_string(cmd1Ms) + " ms");

        auto *core = host.inlineRuntime();
        NT_VERIFY(core != nullptr);
        auto *session = core->queueSession();
        auto *extensions = core->extensionHost();
        NT_VERIFY(session != nullptr && extensions != nullptr);

        // Wait for startup approval / outbox storage load to complete.
        NT_TRY_VERIFY_WITH_TIMEOUT(
            muzaiten::native::getBool(
                extensions->handleIpc("extensions-status", muzaiten::native::Json::object()),
                "storage_ready"),
            5000);
        NT_WAIT(0);

        NT_COMPARE(session->coreSnapshotsLoaded(), false);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});

        {
            namespace nj = muzaiten::native;
            nt::SignalSpy changes(session->snapshotsChanged);
            nt::SignalSpy published(host.snapshotChanged);
            RuntimeIpcClient::Options opts;
            opts.clientId = "snapshot-subscriber";
            opts.subscribeDomains = {"playlists"};
            RuntimeIpcClient subscriber(opts);
            int notifications = 0;
            auto onEvent = subscriber.eventReceived.connectScoped([&](const nj::Json &event) {
                if (nj::getString(event, "domain") == "playlists"
                    && nj::getArrayOrEmpty(event, "changed_keys") == nj::Json::array({"queue_snapshots"}))
                    ++notifications;
            });
            subscriber.connectToRuntime(AppPaths::stateDir(profile, false));
            NT_TRY_VERIFY_WITH_TIMEOUT(subscriber.isSubscribed(), 5000);

            session->saveCurrentQueueAs("First save");
            NT_TRY_COMPARE_WITH_TIMEOUT(changes.count(), std::size_t{1}, 5000);
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 1, 5000);
            NT_TRY_VERIFY_WITH_TIMEOUT(published.count() > 0, 5000);
            NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});
            session->pushCurrentQueueToBacklog("First replacement");
            NT_TRY_COMPARE_WITH_TIMEOUT(changes.count(), std::size_t{2}, 5000);
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 2, 5000);
            NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});
            NT_VERIFY(!session->coreSnapshotsLoaded());

            const auto root = session->loadQueueSnapshotsRoot();
            const auto saved = nj::getArrayOrEmpty(root, "saved");
            const auto backlog = nj::getArrayOrEmpty(root, "backlog");
            NT_COMPARE(saved.size(), std::size_t{3});
            NT_COMPARE(backlog.size(), std::size_t{1});
            const auto firstId = nj::getString(saved.front(), "id");
            const auto expired = nj::getString(backlog.front(), "key");
            NT_COMPARE(nj::getString(saved.front(), "name"), std::string("First save"));
            NT_VERIFY(!saved.front().contains("tracks"));
            NT_VERIFY(!backlog.front().contains("tracks"));

            session->saveCurrentQueueAs("First save");
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 3, 5000);
            NT_VERIFY(session->queueSnapshotByKey(firstId).empty());
            const auto replacement = nj::getArrayOrEmpty(session->loadQueueSnapshotsRoot(), "saved").front();
            NT_COMPARE(nj::getString(replacement, "name"), std::string("First save"));
            session->applySavedQueueLimits(false, false, 0, 1);
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 4, 5000);
            NT_VERIFY(session->queueSnapshotByKey(expired).empty());
            NT_COMPARE(session->removeSnapshots({nj::getString(replacement, "id")}), 1);
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 5, 5000);
            NT_COMPARE(changes.count(), std::size_t{5});

            NT_VERIFY(extensions->setServiceRoute("youtube-music", "example.ytm"));
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 6, 5000);
            NT_VERIFY(extensions->setServiceRoute("youtube-music", ""));
            NT_TRY_COMPARE_WITH_TIMEOUT(notifications, 7, 5000);
            NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});
        }

        // The window requests this list on attach. Counts must be available before track hydration.
        {
            namespace nj = muzaiten::native;
            RuntimeIpcClient::Options opts;
            opts.clientId = "snapshot-list-witness";
            opts.autoSubscribe = false;
            std::optional<nj::Json> reply, roots;
            RuntimeIpcClient window(opts);
            window.connectToRuntime(AppPaths::stateDir(profile, false));
            NT_VERIFY(window.sendCommand("queue-snapshots-list", nj::Json{{"command_id", 42}},
                                         [&](const nj::Json &result) { reply = result; }));
            // This client omits request IDs and matches replies in send order.
            NT_VERIFY(window.sendCommand("files-roots", nj::Json::object(),
                                         [&](const nj::Json &result) { roots = result; }));
            NT_TRY_VERIFY_WITH_TIMEOUT(reply && roots, 5000);
            NT_VERIFY(nj::getArray(*roots, "library_roots") != nullptr);
            NT_VERIFY2(nj::getBool(*reply, "ok"), nj::dumpJsonSafe(*reply));
            NT_COMPARE(nj::getInt(*reply, "command_id"), 42);
            const auto saved = nj::getArrayOrEmpty(*reply, "saved");
            NT_VERIFY(nj::getArrayOrEmpty(*reply, "snapshots") == saved);
            NT_COMPARE(saved.size(), std::size_t{2});
            for (const auto &entry : saved) {
                NT_COMPARE(nj::getInt(entry, "track_count"), 40);
                NT_COMPARE(nj::getString(entry, "kind"), std::string("saved"));
                NT_VERIFY(!nj::getString(entry, "key").empty());
                NT_VERIFY(!entry.contains("tracks"));
            }
            reply.reset();
            const nj::Json args{{"key", nj::getString(saved.front(), "key")}, {"limit", 1}};
            NT_VERIFY(window.sendCommand("queue-snapshot-tracks", args,
                                         [&](const nj::Json &result) { reply = result; }));
            NT_TRY_VERIFY_WITH_TIMEOUT(reply.has_value(), 5000);
            NT_COMPARE(nj::getInt(*reply, "total_count"), 40);
            NT_COMPARE(nj::getArrayOrEmpty(*reply, "tracks").size(), std::size_t{1});
            NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});
            NT_VERIFY(!session->coreSnapshotsLoaded());
        }

        // Hydrate saved queues once explicitly.
        client.requestQueueSnapshots();
        NT_TRY_VERIFY_WITH_TIMEOUT(client.queueSnapshotsLoaded(), 5000);
        const auto &snapshots = client.queueSnapshots();
        NT_COMPARE(static_cast<int>(muzaiten::native::getArrayOrEmpty(snapshots, "saved").size()), 2);
        NT_COMPARE(session->coreSnapshotsLoaded(), true);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Re-running beginApprovalChecks() when routing has not changed MUST NOT emit
        // redundant serviceRoutingChanged or trigger a second refreshCoreSnapshots().
        nt::SignalSpy hostRoutingSpy(extensions->serviceRoutingChanged);
        nt::SignalSpy clientRoutingSpy(client.serviceRoutingChanged);

        extensions->beginApprovalChecks();
        NT_WAIT(50);

        NT_COMPARE(hostRoutingSpy.count(), std::size_t{0});
        NT_COMPARE(clientRoutingSpy.count(), std::size_t{0});
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Passing an identical routing table into QueueSession must remain a no-op.
        session->serviceRoutingChanged();
        NT_WAIT(0);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Genuine routing change (setting an operator preferred service route) MUST emit
        // serviceRoutingChanged on both ExtensionHost and CoreClient, and setting the same
        // route again must be suppressed.
        NT_VERIFY(extensions->setServiceRoute("youtube-music", "example.ytm"));
        NT_TRY_COMPARE_WITH_TIMEOUT(hostRoutingSpy.count(), std::size_t{1}, 2000);
        NT_TRY_COMPARE_WITH_TIMEOUT(clientRoutingSpy.count(), std::size_t{1}, 2000);

        // Repeat identical setServiceRoute -> zero additional emissions.
        NT_VERIFY(extensions->setServiceRoute("youtube-music", "example.ytm"));
        NT_WAIT(0);
        NT_COMPARE(hostRoutingSpy.count(), std::size_t{1});
        NT_COMPARE(clientRoutingSpy.count(), std::size_t{1});

        // Genuine clearing of the preferred route -> emits once more.
        NT_VERIFY(extensions->setServiceRoute("youtube-music", ""));
        NT_TRY_COMPARE_WITH_TIMEOUT(hostRoutingSpy.count(), std::size_t{2}, 2000);
        NT_TRY_COMPARE_WITH_TIMEOUT(clientRoutingSpy.count(), std::size_t{2}, 2000);

        bool stopped = false;
        auto stopConn = host.stopped.connectScoped([&](bool) { stopped = true; });
        host.shutdown(std::chrono::milliseconds(5000));
        NT_TRY_VERIFY_WITH_TIMEOUT(stopped, 6000);
    }

    // Verifies live muzaiten-runtime admits cmd_1 immediately after runtime_ready without
    // stalling behind redundant snapshot reloads or eager GStreamer init.
    void liveHeadlessRuntimeAdmitsImmediateCmd1Promptly()
    {
        const std::string bin = runtimeBinaryPath();
        NT_VERIFY2(!bin.empty(), "MUZAITEN_RUNTIME_BINARY not found");

        nt::TempDir tempDir;
        NT_VERIFY(tempDir.isValid());
        const std::string homeDir = tempDir.filePathString("home");
        const std::string runDir = tempDir.filePathString("run");
        const std::string stateRoot = tempDir.filePathString("profile");
        const std::string stateDir = (tempDir.filePath("profile") / "state").string();
        for (const char *rel : {"home", "run", "profile", "xdg-data", "xdg-state", "xdg-cache", "xdg-config"}) {
            NT_VERIFY(tempDir.mkpath(rel));
        }
        ::chmod(runDir.c_str(), 0700);

        nt::ScopedEnv runEnv("XDG_RUNTIME_DIR", runDir);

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
            {"MUZAITEN_STARTUP_TIMING", "1"},
            {"QT_QPA_PLATFORM", "offscreen"},
        };

        spec.executable = bin;
        spec.args = {"--state-root", stateRoot};
        const auto dbus = nt::findExecutable("dbus-run-session");
        if (!inIsolatedTestSession() && dbus.has_value()) {
            spec.args.insert(spec.args.begin(), bin);
            spec.args.insert(spec.args.begin(), "--");
            spec.executable = dbus->string();
        }

        nt::AsyncProcess proc;
        NT_VERIFY(proc.start(spec));
        const auto killProc = nt::makeScopeGuard([&] {
            if (proc.isRunning()) {
                proc.terminate(5000);
                if (proc.isRunning()) {
                    proc.kill();
                    (void)proc.waitForFinished(5000);
                }
            }
        });
        NT_VERIFY(proc.waitForStarted(5000));

        std::string stderrBuf;
        NT_TRY_VERIFY_WITH_TIMEOUT(([&] {
            stderrBuf += proc.readAllStandardError();
            return stderrBuf.find("startup runtime_ready ") != std::string::npos;
        })(), 15000);
        NT_VERIFY(stderrBuf.find("startup gst_init_start ") == std::string::npos);

        RuntimeIpcClient::Options opts;
        opts.clientId = "cmd1-witness";
        opts.accessTier = muzaiten::AccessTier::Administrative;
        opts.autoSubscribe = false;
        RuntimeIpcClient client(opts);

        std::optional<muzaiten::native::Json> cmd1Reply;
        const auto timerStart = std::chrono::steady_clock::now();
        client.connectToRuntime(stateDir);
        NT_VERIFY(client.sendCommand("volume", muzaiten::native::Json{{"percent", 64}},
                                     [&](const muzaiten::native::Json &r) { cmd1Reply = r; }));
        NT_TRY_VERIFY_WITH_TIMEOUT(cmd1Reply.has_value(), 5000);
        const auto cmd1Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - timerStart).count();
        NT_VERIFY(muzaiten::native::getBool(*cmd1Reply, "ok"));
        NT_VERIFY2(cmd1Ms < 50, "Headless runtime cmd_1 stalled at " + std::to_string(cmd1Ms) + " ms");

        std::optional<muzaiten::native::Json> shutdownReply;
        NT_VERIFY(client.requestRuntimeShutdown(true, [&](const muzaiten::native::Json &r) { shutdownReply = r; }));
        NT_TRY_VERIFY_WITH_TIMEOUT(shutdownReply.has_value(), 10000);
        NT_VERIFY(muzaiten::native::getBool(*shutdownReply, "ok"));
        if (proc.isRunning()) {
            NT_VERIFY(proc.waitForFinished(10000));
        }
        NT_VERIFY(proc.exitedNormally());
        NT_COMPARE(proc.exitCode(), 0);
    }

    void transportDuringFirstPlayback()
    {
        using State = PlaybackBackend::State;
        using Policy = GStreamerPlaybackBackend::InitPolicy;
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const auto first = dir.filePath("first.wav");
        const auto second = dir.filePath("second.wav");
        NT_VERIFY(writeSilentWav(first, 12000));
        NT_VERIFY(writeSilentWav(second, 7000));
        const auto url = muzaiten::native::fileUrlFromLocalPath(first.string());
        nt::ScopedEnv silent("MUZAITEN_DEMO_SILENT_AUDIO", "1");
        GStreamerPlaybackBackend paused(Policy::Lazy), stopped(Policy::Lazy), replaced(Policy::Lazy);

        // Hold the scan before it reads the registry, even on a warm machine.
        static const auto owner = std::this_thread::get_id();
        static std::binary_semaphore entered(0), release(0);
        StartupTiming::observe = [](const char *phase, std::int64_t, bool) {
            if (std::string_view(phase) != "gst_init_start" || std::this_thread::get_id() == owner) return;
            entered.release();
            release.acquire();
        };
        {
            const auto unblock = nt::makeScopeGuard([] { release.release(); });
            paused.play(url);
            NT_COMPARE(paused.state(), State::Buffering);
            NT_VERIFY(entered.try_acquire_for(std::chrono::seconds(3)));
            NT_VERIFY(paused.hasSource() && paused.sourceStartPending());
            paused.pause();
            paused.seek(3000);
            NT_COMPARE(paused.state(), State::Paused);
            NT_COMPARE(paused.resumePosition(), 3000);
            stopped.play(url);
            stopped.stop();
            replaced.play(url);
            replaced.seek(5000);
            replaced.play(muzaiten::native::fileUrlFromLocalPath(second.string()));
            NT_COMPARE(replaced.state(), State::Buffering);
            NT_COMPARE(replaced.resumePosition(), 0);
            NT_VERIFY(!paused.isOutputInitialized() && !replaced.isOutputInitialized());
        }
        NT_TRY_COMPARE_WITH_TIMEOUT(replaced.state(), State::Playing, 8000);
        NT_TRY_COMPARE_WITH_TIMEOUT(replaced.duration(), 7000, 3000);
        NT_TRY_COMPARE_WITH_TIMEOUT(paused.position(), 3000, 3000);
        NT_COMPARE(paused.state(), State::Paused);
        NT_COMPARE(stopped.state(), State::Stopped);
        NT_VERIFY(!stopped.hasSource() && !stopped.isOutputInitialized());
        paused.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(paused.state(), State::Playing, 3000);
        StartupTiming::observe = nullptr;
    }

    // Verifies GStreamerPlaybackBackend::InitPolicy::Lazy defers pipeline/GStreamer init
    // across setProfile/setVolume/outputStatus and initializes cleanly on first playback.
    void lazyGStreamerBackendInitializesOnFirstPlayback()
    {
        nt::TempDir tempDir;
        NT_VERIFY(tempDir.isValid());
        const auto wav = tempDir.filePath("lazy.wav");
        NT_VERIFY(writeSilentWav(wav, 3000));

        nt::ScopedEnv silentEnv("MUZAITEN_DEMO_SILENT_AUDIO", "1");

        GStreamerPlaybackBackend backend(GStreamerPlaybackBackend::InitPolicy::Lazy);
        NT_COMPARE(backend.isOutputInitialized(), false);

        PlaybackProfile profile;
        backend.setProfile(profile);
        backend.setVolume(0.75);
        NT_COMPARE(backend.isOutputInitialized(), false);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::System);
        NT_COMPARE(backend.outputStatus().transport, std::string("silent"));

        profile.sharedEndpoint = "pinned_sink";
        profile.sharedEndpointLabel = "Pinned";
        backend.setProfile(profile);
        NT_COMPARE(backend.isOutputInitialized(), false);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Unsupported);
        NT_COMPARE(backend.outputStatus().preferredLabel, std::string("Pinned"));

        profile.sharedEndpoint.clear();
        backend.setProfile(profile);
        NT_COMPARE(backend.isOutputInitialized(), false);

        // First playback lazily initializes GStreamer and plays cleanly.
        backend.play(muzaiten::native::fileUrlFromLocalPath(wav.string()));
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.isOutputInitialized(), 5000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 5000);
        backend.stop();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Stopped);

        // DSD support and shared endpoint queries remain fully functional.
        (void)backend.dsdSupport();
        (void)backend.sharedEndpoints("auto");
    }
};

NT_MAIN(StartupStallRegressionTest)
