#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeIpcV2.h"
#undef private

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/MediaRef.h"
#include "core/Playlist.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableReadBarrier.h"
#include "extensions/ExtensionHost.h"
#include "ipc/IpcServer.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/LocalCatalogue.h"

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace nj = muzaiten::native;
using nj::Json;

class CountingPlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override
    {
        ++playCount;
        lastUrl = url;
        source_ = url;
        position_ = 0;
        setState(State::Playing);
    }
    void loadPaused(const std::string &url) override
    {
        ++loadPausedCount;
        lastUrl = url;
        source_ = url;
        setState(State::Paused);
    }
    void prepareNext(const std::string &) override {}
    void pause() override { setState(State::Paused); }
    void resume() override { setState(State::Playing); }
    void stop() override
    {
        ++stopCount;
        source_.clear();
        setState(State::Stopped);
    }
    void seek(std::int64_t positionMs) override
    {
        position_ = positionMs;
        positionChanged(positionMs);
    }
    void setVolume(double) override {}
    State state() const override { return state_; }
    bool hasSource() const override { return !source_.empty(); }
    std::int64_t position() const override { return position_; }
    std::int64_t duration() const override { return 180000; }

    int playCount = 0;
    int loadPausedCount = 0;
    int stopCount = 0;
    std::string lastUrl;

private:
    void setState(State next)
    {
        state_ = next;
        stateChanged(next);
    }

    std::string source_;
    State state_ = State::Stopped;
    std::int64_t position_ = 0;
};

class LocalSocketIpcClient final {
public:
    ~LocalSocketIpcClient() { close(); }

    bool connectTo(const std::string &socketPath)
    {
        close();
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) return false;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (socketPath.size() >= sizeof(addr.sun_path)) {
            close();
            return false;
        }
        std::memcpy(addr.sun_path, socketPath.c_str(), socketPath.size() + 1);
        if (::connect(fd_, reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr)) != 0) {
            close();
            return false;
        }
        const int flags = ::fcntl(fd_, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
        return true;
    }

    void close()
    {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        rxBuf_.clear();
    }

    Json request(const std::string &command, const Json &args = Json::object(), int timeoutMs = 5000)
    {
        if (fd_ < 0) return Json::object();
        Json req{
            {"command", command},
            {"args", args},
        };
        const std::string line = req.dump() + "\n";
        std::size_t written = 0;
        auto &loop = nj::EventLoop::requireCurrent();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (written < line.size()) {
            const ssize_t n = ::write(fd_, line.data() + written, line.size() - written);
            if (n > 0) {
                written += static_cast<std::size_t>(n);
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                if (std::chrono::steady_clock::now() >= deadline) return Json::object();
                loop.runOnce(5);
                continue;
            }
            return Json::object();
        }
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto msg = popLine()) {
                if (msg->contains("ok")) {
                    return *msg;
                }
                events.push_back(std::move(*msg));
                continue;
            }
            pumpRead();
            if (auto msg = popLine()) {
                if (msg->contains("ok")) {
                    return *msg;
                }
                events.push_back(std::move(*msg));
                continue;
            }
            loop.runOnce(5);
        }
        return Json::object();
    }

    void drainEvents(int waitMs = 20)
    {
        auto &loop = nj::EventLoop::requireCurrent();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
        do {
            loop.runOnce(5);
            pumpRead();
            while (auto msg = popLine()) {
                events.push_back(std::move(*msg));
            }
        } while (std::chrono::steady_clock::now() < deadline);
    }

    std::vector<Json> events;

private:
    void pumpRead()
    {
        if (fd_ < 0) return;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd_, buf, sizeof(buf));
            if (n > 0) {
                rxBuf_.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            break;
        }
    }

    std::optional<Json> popLine()
    {
        const auto pos = rxBuf_.find('\n');
        if (pos == std::string::npos) return std::nullopt;
        const std::string line = rxBuf_.substr(0, pos);
        rxBuf_.erase(0, pos + 1);
        auto parsed = nj::parseJsonObject(line);
        if (!parsed) return std::nullopt;
        return std::move(*parsed);
    }

    int fd_ = -1;
    std::string rxBuf_;
};

std::string writeGatedRadioExtensionScript(const nt::TempDir &root, const std::string &id)
{
    const std::string scriptPath = root.filePathString("gated_radio_" + id + ".py");
    const std::string script = R"PY(#!/usr/bin/python3
import json, os, sys, threading, time
owner, media_uri, gate_path, hang_gate_path, log_path = sys.argv[1:]
io_lock = threading.Lock()

def send(kind, **body):
    with io_lock:
        print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

def log_line(text):
    with io_lock:
        with open(log_path, "a") as out:
            print(text, file=out, flush=True)

def track_row(key, title):
    return dict(
        item=key,
        title=title,
        artist="Radio Artist",
        album="Radio Album",
        duration_ms=180000,
    )

context = {}

def handle_radio_start(rid, sid, ctx):
    log_line(f"radio.start:{sid}")
    if sid == "seed-hang":
        deadline = time.monotonic() + 3.0
        while not os.path.exists(hang_gate_path) and time.monotonic() < deadline:
            time.sleep(0.01)
        send("reply", id=rid, result=dict(ctx, session_id="rs-hang", next_cursor="",
            title="Late Radio", tracks=[track_row("late-1", "Late Track 1")]))
        return
    if not sid.startswith("fast-"):
        deadline = time.monotonic() + 6.0
        while not os.path.exists(gate_path) and time.monotonic() < deadline:
            time.sleep(0.01)
    if sid.startswith("seed-fail"):
        send("reply", id=rid, error=dict(ctx, code="upstream_unavailable",
            message="Radio backend down"))
    elif sid == "seed-empty":
        send("reply", id=rid, result=dict(ctx, session_id="rs-empty", next_cursor="",
            title="Empty Radio", tracks=[]))
    elif sid == "seed-dup-only":
        send("reply", id=rid, result=dict(ctx, session_id="rs-dup", next_cursor="",
            title="Dup Radio", tracks=[track_row(sid, "Duplicate Seed")]))
    elif sid == "seed-short":
        send("reply", id=rid, result=dict(ctx, session_id="rs-short", next_cursor="cur-short",
            title="Short Radio", tracks=[track_row("short-r1", "Short Pick 1")]))
    else:
        send("reply", id=rid, result=dict(ctx, session_id="rs-" + sid, next_cursor="cur-next",
            title="Fixture Radio",
            tracks=[
                track_row(sid, "Duplicate Of Seed"),
                track_row(sid + "-r1", "Radio Pick 1"),
                track_row(sid + "-r2", "Radio Pick 2"),
            ]))

for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="acct-1", name="Acct 1"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue", "radio"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            res = dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2)))
            if p.get("item", "").startswith("seed-fail-meta"):
                res["metadata"] = dict(isrc="USRC17607839", like_status="like")
            send("reply", id=rid, result=res)
        elif method == "radio.start":
            seed = p.get("seed", {})
            sid = seed.get("id", "")
            threading.Thread(target=handle_radio_start, args=(rid, sid, dict(context)), daemon=True).start()
        elif method == "radio.next":
            log_line(f"radio.next:{p.get('cursor', '')}")
            send("reply", id=rid, result=dict(context, session_id=p.get("session_id", ""), next_cursor="",
                title="Fixture Radio", tracks=[track_row("next-1", "Next Radio Pick")]))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY";
    if (!nt::writeFile(scriptPath, script)) return {};
    if (::chmod(scriptPath.c_str(), 0700) != 0) return {};
    return scriptPath;
}

std::vector<std::string> readLogLines(const std::string &path)
{
    std::vector<std::string> out;
    const auto text = nj::readFileText(std::filesystem::path(path));
    if (!text) return out;
    std::size_t pos = 0;
    while (pos < text->size()) {
        const auto nl = text->find('\n', pos);
        const auto end = nl == std::string::npos ? text->size() : nl;
        if (end > pos) out.push_back(text->substr(pos, end - pos));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

} // namespace

class ImmediateRadioAndPlaylistCacheTest final {
public:
    NT_SUITE(ImmediateRadioAndPlaylistCacheTest)
        NT_CASE(immediateSwitchBlocksAutoplayAndCommitsWithSingleUndo)
        NT_CASE(failureAndEmptyRadioRestoreExactPreviousQueueAndState)
        NT_CASE(userEditWhilePendingSurvivesArrivalAndFailure)
        NT_CASE(cancelAndUndoWhilePendingRestoreSilentlyAndIgnoreLateReplies)
        NT_CASE(deadlineTimeoutRollsBackAndIgnoresLateReply)
        NT_CASE(seedEndsWhilePendingAutoStartsUnlessExplicitlyStopped)
        NT_CASE(collectionOrServiceRadioStartedWhilePendingDiscardsPendingSafely)
        NT_CASE(doubleClickAndSupersedePreservePreviousQueueAndBacklog)
        NT_CASE(failureOrCancelPreservesEarlierUndoHistory)
        NT_CASE(singleUndoAfterPlaybackMovesToRadioTrackAndAfterTopUp)
        NT_CASE(rollbackReSchedulesAutoplayTopUpWhenSeedAtTail)
        NT_CASE(metadataBackfillAndRatingWhilePendingDoNotBlockRollback)
        NT_CASE(detachObservedQueueRemovesPersistedLink)
        NT_CASE(corePlaylistsWarmCacheAndTracksSnapshotPaging)
    NT_END_SUITE()

private:
    struct RadioTestEnv {
        nt::TempDir root{"muzaiten-imm-radio-"};
        std::unique_ptr<nt::ScopedEnv> stateEnv;
        std::unique_ptr<nt::RuntimeFixture> runtime;
        CountingPlayback *backend = nullptr;
        std::string extId = "fixture.immediate.radio";
        std::string gatePath;
        std::string hangGatePath;
        std::string logPath;
        std::vector<Track> localTracks;
        std::vector<std::string> notices;
        std::vector<Json> dynamicQueueEvents;
        std::vector<nj::ScopedConnection> conns;
        std::string connId;

        bool setup(bool coreMode = false)
        {
            if (!root.isValid()) return false;
            stateEnv = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", root.pathString());
            std::optional<muzaiten::domain::GenerationId> genId;
            if (coreMode) {
                genId = muzaiten::domain::GenerationId::mint();
                const auto pairRes = muzaiten::domain::HistoryPath::checked(AppPaths::resolveProfile(), *genId);
                if (!pairRes) return false;
                bool opened = false;
                std::string openErr;
                muzaiten::domain::DomainCoordinator owner(*pairRes, muzaiten::domain::DomainOpen::InitializePair,
                    [&](muzaiten::domain::CoreResult<void> res) {
                        opened = res.has_value();
                        if (!res) openErr = res.error().detail;
                    });
                if (!nt::waitFor([&] { return opened || !openErr.empty(); }, 5000) || !opened) return false;
                bool closed = false;
                owner.close([&] { closed = true; });
                if (!nt::waitFor([&] { return closed; }, 5000)) return false;
            }
            if (!root.mkpath("data/extensions")) return false;
            if (!root.mkpath("data/extensions-data/" + extId)) return false;
            const auto mediaPath = root.filePath("data/extensions-data/" + extId + "/audio.flac");
            if (!nt::writeFile(mediaPath, "")) return false;
            const std::string mediaUri = nj::fileUrlFromLocalPath(mediaPath.string());
            gatePath = root.filePathString("radio.gate");
            hangGatePath = root.filePathString("radio.hang.gate");
            logPath = root.filePathString("radio.log");

            const std::string script = writeGatedRadioExtensionScript(root, extId);
            if (script.empty()) return false;

            const Json manifest{
                {"manifest_version", 1},
                {"id", extId},
                {"name", "Radio Fixture"},
                {"version", "1.0.0"},
                {"executable", script},
                {"args", Json::array({extId, mediaUri, gatePath, hangGatePath, logPath})},
                {"protocol_versions", Json::array({1})},
                {"capabilities", Json::array({"connections", "catalogue", "media.resolve", "radio"})},
                {"services", Json::array({"test-music"})},
                {"service_items", Json{
                    {"recording", Json{{"service", "test-music"}, {"item", "recording"}, {"playable", true}}},
                }},
                {"destinations", Json::array({Json{{"id", "home"}, {"label", "Home"}}})},
            };
            if (!nt::writeFile(root.filePath("data/extensions/" + extId + ".extension.json"), manifest.dump())) {
                return false;
            }

            runtime = std::make_unique<nt::RuntimeFixture>([this]() -> PlaybackBackend * {
                backend = new CountingPlayback;
                return backend;
            });
            if (!runtime->start({}, 10000, genId ? &*genId : nullptr)) return false;
            auto &core = runtime->core();
            auto *host = core.extensionHost();
            if (!nt::waitFor([&] {
                return nj::getBool(host->handleIpc("extensions-status", Json::object()), "storage_ready");
            }, 5000)) return false;
            if (!host->setEnabled(extId, true, false)) return false;
            if (!nj::getBool(host->handleIpc("extensions-connect", Json{{"id", extId}}), "ok")) return false;
            if (!nt::waitFor([&] { return !host->activeConnectionId(extId).empty(); }, 5000)) return false;
            connId = host->activeConnectionId(extId);

            const Track probe = makeExtTrack("probe", "Probe");
            if (!nt::waitFor([&] { return host->readyTrackSession(probe, "radio").has_value(); }, 5000)) {
                return false;
            }

            for (int i = 0; i < 6; ++i) {
                Track t;
                const std::string fname = "local-" + std::to_string(i) + ".flac";
                const std::string fpath = root.filePathString(fname);
                t.parentDir = root.pathString();
                t.filename = fname;
                t.path = fpath;
                t.artistName = t.albumArtistName = "Local Artist";
                t.albumTitle = "Local Album";
                t.title = "Local Track " + std::to_string(i);
                t.codec = "flac";
                t.durationMs = 180000;
                if (!nt::writeFile(fpath, "")) return false;
                if (!core.database()->upsertTrack(t)) return false;
                localTracks.push_back(std::move(t));
            }

            conns.push_back(core.notice.connectScoped(core.aliveToken(), [this](std::string msg, int) {
                notices.push_back(std::move(msg));
            }));
            conns.push_back(core.dynamicQueueStateChanged.connectScoped(core.aliveToken(), [this] {
                auto &c = runtime->core();
                dynamicQueueEvents.push_back(Json{
                    {"queue_revision", static_cast<std::int64_t>(c.player()->queueRevision())},
                    {"queue_count", static_cast<int>(c.player()->queue().size())},
                    {"queue_radio_start", c.queueRadioStartJson()},
                    {"dynamic_queue_has_more", c.dynamicQueueHasMore()},
                });
            }));
            return true;
        }

        Track makeExtTrack(const std::string &itemId, const std::string &title) const
        {
            Track t;
            t.path = MediaRef{extId, itemId}.toUri();
            t.title = title;
            t.artistName = "Radio Artist";
            t.albumTitle = "Radio Album";
            t.durationMs = 180000;
            t.extensionConnectionId = connId;
            return t;
        }

        Json radioTargetFor(const Track &track) const
        {
            auto session = runtime->core().extensionHost()->readyTrackSession(track, "radio");
            if (!session) return Json::object();
            return Json{
                {"extension_id", session->extension},
                {"connection_id", session->connection.id},
                {"connection_generation", session->connection.generation},
                {"process_generation", static_cast<std::int64_t>(session->processGeneration)},
            };
        }

        Json startRadioIpc(const Track &row, const std::string &actor = "ui")
        {
            return runtime->core().dispatchIpcCommand("extension-radio-start", Json{
                {"occurrence_id", row.queueOccurrenceId},
                {"target", radioTargetFor(row)},
            }, actor, 1);
        }

        void releaseGate() const { (void)nt::writeFile(gatePath, "go\n"); }
        void clearGate() const { std::error_code ec; std::filesystem::remove(gatePath, ec); }
        void releaseHangGate() const { (void)nt::writeFile(hangGatePath, "go\n"); }
        void clearHangGate() const { std::error_code ec; std::filesystem::remove(hangGatePath, ec); }
    };

public:
    void immediateSwitchBlocksAutoplayAndCommitsWithSingleUndo()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        core.setQueueAutoplay(true);
        const Track prevA = env.localTracks[0];
        const Track seed = env.makeExtTrack("seed-ok", "Seed Song");
        const Track prevB = env.localTracks[1];
        player->resetQueue({prevA, seed, prevB}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        env.backend->seek(42000);
        const int playsBefore = env.backend->playCount;
        const std::string seedOcc = player->queue()[1].queueOccurrenceId;
        const std::vector<std::string> origOccs{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };

        env.dynamicQueueEvents.clear();
        const Json reply = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY2(nj::getBool(reply, "started"), reply.dump().c_str());
        NT_VERIFY(nj::getBool(reply, "pending"));
        NT_VERIFY(nj::getInt64(reply, "request_id", 0) > 0);
        NT_COMPARE(nj::getString(reply, "seed_occurrence_id"), seedOcc);

        // Queue switched immediately to [seed] without resetting playback or position.
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, seedOcc);
        NT_COMPARE(player->queueIndex(), 0);
        NT_COMPARE(env.backend->playCount, playsBefore);
        NT_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        NT_COMPARE(env.backend->position(), std::int64_t{42000});

        const Json status = nj::getObjectOrEmpty(reply, "status");
        const Json qrs = nj::getObjectOrEmpty(status, "queue_radio_start");
        NT_COMPARE(nj::getString(qrs, "state"), std::string("pending"));
        NT_COMPARE(nj::getString(qrs, "seed_occurrence_id"), seedOcc);
        NT_COMPARE(nj::getString(qrs, "source"), std::string("Radio Fixture"));
        NT_COMPARE(nj::getString(qrs, "label"), std::string("Autoplay"));
        NT_COMPARE(nj::getString(qrs, "error"), std::string{});

        // maybeTopUpDynamicQueue must stay blocked while radio start is pending.
        core.maybeTopUpDynamicQueue(0);
        NT_WAIT(40);
        NT_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(readLogLines(env.logPath).size(), std::size_t{1});

        // Release gate -> radio tracks arrive cleanly, duplicate seed skipped.
        env.dynamicQueueEvents.clear();
        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, seedOcc);
        NT_COMPARE(player->queue()[1].title, std::string("Radio Pick 1"));
        NT_COMPARE(player->queue()[2].title, std::string("Radio Pick 2"));
        NT_VERIFY(core.queueRadioStartJson().is_null());
        NT_VERIFY(core.dynamicQueueHasMore());
        NT_COMPARE(env.backend->playCount, playsBefore);
        NT_COMPARE(env.backend->position(), std::int64_t{42000});

        // Same dynamic_queue event cleared queue_radio_start and carried the new queue revision.
        NT_VERIFY(!env.dynamicQueueEvents.empty());
        const Json &commitEv = env.dynamicQueueEvents.back();
        NT_VERIFY(commitEv["queue_radio_start"].is_null());
        NT_COMPARE(nj::getInt(commitEv, "queue_count", 0), 3);
        NT_COMPARE(nj::getInt64(commitEv, "queue_revision", 0), static_cast<std::int64_t>(player->queueRevision()));

        // Single undo step reverts BOTH initial clear AND appended radio tracks back to exact previous queue.
        const Json undoReply = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 2);
        NT_VERIFY2(nj::getBool(undoReply, "applied"), undoReply.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccs[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccs[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccs[2]);
        NT_COMPARE(player->queueIndex(), 1);
        NT_COMPARE(env.backend->playCount, playsBefore);
    }

    void failureAndEmptyRadioRestoreExactPreviousQueueAndState()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        const Track prevA = env.localTracks[0];
        const Track seedFail = env.makeExtTrack("seed-fail", "Failing Seed");
        const Track prevTail = env.makeExtTrack("prev-tail", "Prior Tail");
        player->resetQueue({prevA, seedFail, prevTail}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        env.backend->seek(19000);

        // Install prior continuation, generated mark, and autoplay state to verify exact restoration.
        const auto session = core.extensionHost()->readyTrackSession(seedFail, "radio").value();
        const std::string tailOcc = player->queue()[2].queueOccurrenceId;
        core.m_serviceRadio = AppCore::ServiceRadioContinuation{session, "prior-rs", "prior-cur", tailOcc};
        core.m_queueSession->beginGeneratedBatch("radio", true);
        core.m_queueSession->markGenerated({tailOcc});
        const std::string priorRun = core.queueAutoplayRun();
        NT_VERIFY(!priorRun.empty());
        const int playsBefore = env.backend->playCount;
        const std::vector<std::string> origOccs{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };

        // 1. Failing radio while unedited -> auto-restores exact previous queue and state.
        env.notices.clear();
        const Json startFail = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(startFail, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        env.releaseGate();
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccs[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccs[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccs[2]);
        NT_COMPARE(player->queueIndex(), 1);
        NT_COMPARE(env.backend->playCount, playsBefore);
        NT_COMPARE(env.backend->position(), std::int64_t{19000});
        NT_VERIFY(core.m_serviceRadio.has_value());
        NT_COMPARE(core.m_serviceRadio->id, std::string("prior-rs"));
        NT_COMPARE(core.m_serviceRadio->cursor, std::string("prior-cur"));
        NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().contains(tailOcc));
        NT_COMPARE(core.queueAutoplayRun(), priorRun);
        NT_VERIFY(!env.notices.empty());
        NT_VERIFY(env.notices.back().contains("Previous queue restored."));

        // 2. Empty radio while unedited -> auto-restores with source-specific notice.
        env.clearGate();
        env.notices.clear();
        const Track seedEmpty = env.makeExtTrack("seed-empty", "Empty Seed");
        player->resetQueue({prevA, seedEmpty, prevTail}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const int playsBeforeEmpty = env.backend->playCount;
        const std::string emptyOcc = player->queue()[1].queueOccurrenceId;
        const Json startEmpty = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(startEmpty, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        env.releaseGate();
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, emptyOcc);
        NT_COMPARE(env.backend->playCount, playsBeforeEmpty);
        NT_VERIFY(!env.notices.empty());
        NT_COMPARE(env.notices.back(), std::string("Radio Fixture returned no radio tracks. Previous queue restored."));
    }

    void userEditWhilePendingSurvivesArrivalAndFailure()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        // 1. User appends a track while pending -> survives arrival, radio tracks append at tail.
        const Track seedOk = env.makeExtTrack("seed-ok", "Seed Ok");
        player->resetQueue({env.localTracks[0], seedOk}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::string seedOcc = player->queue()[1].queueOccurrenceId;

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        player->appendTracks({env.localTracks[2]}, "umber");
        NT_COMPARE(player->queue().size(), std::size_t{2});
        const std::string userAddedOcc = player->queue()[1].queueOccurrenceId;

        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{4});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, seedOcc);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, userAddedOcc);
        NT_COMPARE(player->queue()[2].title, std::string("Radio Pick 1"));
        NT_COMPARE(player->queue()[3].title, std::string("Radio Pick 2"));
        NT_VERIFY(core.queueRadioStartJson().is_null());

        // 2. User appends a track while pending, then radio fails -> keeps user edits & sets state="failed".
        env.clearGate();
        const Track seedFail = env.makeExtTrack("seed-fail", "Seed Fail");
        player->resetQueue({env.localTracks[0], seedFail}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::string failSeedOcc = player->queue()[1].queueOccurrenceId;

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        player->appendTracks({env.localTracks[3]}, "umber");
        const std::string editedOcc = player->queue()[1].queueOccurrenceId;

        env.releaseGate();
        NT_TRY_VERIFY(nj::getString(core.queueRadioStartJson(), "state") == "failed");
        NT_COMPARE(player->queue().size(), std::size_t{2});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, failSeedOcc);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, editedOcc);
        const Json failedObj = core.queueRadioStartJson();
        NT_COMPARE(nj::getString(failedObj, "state"), std::string("failed"));
        NT_VERIFY(!nj::getString(failedObj, "error").empty());
    }

    void cancelAndUndoWhilePendingRestoreSilentlyAndIgnoreLateReplies()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        // 1. queue-radio-cancel restores previous queue silently and ignores late reply.
        const Track seed = env.makeExtTrack("seed-ok", "Seed Cancel");
        player->resetQueue({env.localTracks[0], seed, env.localTracks[1]}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const int playsBefore = env.backend->playCount;

        env.notices.clear();
        const Json started = env.startRadioIpc(player->queue()[1], "umber");
        const std::int64_t reqId = nj::getInt64(started, "request_id", 0);
        NT_VERIFY(reqId > 0);
        NT_COMPARE(player->queue().size(), std::size_t{1});

        // Mismatched numeric or string ID does not cancel; invalid ID errors without cancelling.
        const Json wrongCancel = core.dispatchIpcCommand("queue-radio-cancel", Json{{"id", reqId + 999}}, "umber", 2);
        NT_VERIFY(!nj::getBool(wrongCancel, "cancelled"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        const Json wrongStrCancel = core.dispatchIpcCommand("queue-radio-cancel",
            Json{{"id", std::to_string(reqId + 999)}}, "umber", 2);
        NT_VERIFY(!nj::getBool(wrongStrCancel, "cancelled"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        const Json invalidStrCancel = core.dispatchIpcCommand("queue-radio-cancel",
            Json{{"id", "not-a-number"}}, "umber", 2);
        NT_VERIFY(nj::hasField(invalidStrCancel, "error"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        // Matching ID cancels and restores silently.
        const Json cancelReply = core.dispatchIpcCommand("queue-radio-cancel", Json{{"id", reqId}}, "umber", 3);
        NT_VERIFY(nj::getBool(cancelReply, "cancelled"));
        NT_VERIFY(nj::getBool(cancelReply, "restored"));
        NT_VERIFY(core.queueRadioStartJson().is_null());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(env.backend->playCount, playsBefore);
        NT_VERIFY(env.notices.empty());

        // Release gate -> late reply must be ignored completely.
        env.releaseGate();
        NT_WAIT(80);
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_VERIFY(core.queueRadioStartJson().is_null());

        // 2. Undo while pending restores previous queue silently and ignores late reply.
        env.clearGate();
        env.notices.clear();
        const Json started2 = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(started2, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        const Json undoReply = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 4);
        NT_VERIFY(nj::getBool(undoReply, "applied"));
        NT_VERIFY(core.queueRadioStartJson().is_null());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_VERIFY(env.notices.empty());

        env.releaseGate();
        NT_WAIT(80);
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_VERIFY(core.queueRadioStartJson().is_null());

        // 3. Starting radio on a non-current seed jumps to it and keeps only seed at row 0.
        env.clearGate();
        const Track nonCurrentSeed = env.makeExtTrack("seed-ok-2", "Non Current Seed");
        player->resetQueue({env.localTracks[0], env.localTracks[1], nonCurrentSeed}, 0);
        player->playAt(0);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::string nonCurOcc = player->queue()[2].queueOccurrenceId;
        const Json startedNonCur = env.startRadioIpc(player->queue()[2], "umber");
        NT_VERIFY(nj::getBool(startedNonCur, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, nonCurOcc);
        NT_COMPARE(player->queueIndex(), 0);

        // 4. Clear/Replace while pending cancels silently and ignores late reply.
        player->resetQueue({env.localTracks[2], env.localTracks[3]}, 0);
        NT_VERIFY(core.queueRadioStartJson().is_null());
        env.releaseGate();
        NT_WAIT(80);
        NT_COMPARE(player->queue().size(), std::size_t{2});
        NT_COMPARE(player->queue()[0].path, env.localTracks[2].path);
        NT_VERIFY(core.queueRadioStartJson().is_null());

        // 5. Second extension-radio-start while pending cancels the prior request silently.
        env.clearGate();
        const Track seedA = env.makeExtTrack("seed-hang", "Seed A");
        const Track seedB = env.makeExtTrack("seed-ok", "Seed B");
        player->resetQueue({seedA, seedB}, 0);
        player->playAt(0);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const Json reqA = env.startRadioIpc(player->queue()[0], "umber");
        NT_VERIFY(nj::getBool(reqA, "pending"));
        const std::int64_t idA = nj::getInt64(reqA, "request_id", 0);
        player->appendTracks({seedB}, "umber");
        const std::string seedBOcc = player->queue()[1].queueOccurrenceId;
        const Json reqB = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(reqB, "pending"));
        NT_VERIFY(nj::getInt64(reqB, "request_id", 0) > idA);
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, seedBOcc);
        // Release prior hanging request A first -> must be ignored!
        env.releaseHangGate();
        NT_WAIT(60);
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(nj::getString(core.queueRadioStartJson(), "state"), std::string("pending"));
        // Release second request B -> commits cleanly.
        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, seedBOcc);
        NT_VERIFY(core.queueRadioStartJson().is_null());
    }

    void deadlineTimeoutRollsBackAndIgnoresLateReply()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        core.setRadioStartTimeoutMs(120);
        const Track seedHang = env.makeExtTrack("seed-hang", "Hanging Seed");
        player->resetQueue({env.localTracks[0], seedHang, env.localTracks[1]}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const int playsBefore = env.backend->playCount;

        env.notices.clear();
        const Json started = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(started, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        // Deadline fires in ~120 ms, restoring previous queue cleanly.
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);
        NT_COMPARE(env.backend->playCount, playsBefore);
        NT_VERIFY(!env.notices.empty());
        NT_COMPARE(env.notices.back(), std::string("Could not start radio. Previous queue restored."));

        // Release hanging extension reply -> late reply must be ignored.
        env.releaseHangGate();
        NT_WAIT(80);
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_VERIFY(core.queueRadioStartJson().is_null());
    }

    void seedEndsWhilePendingAutoStartsUnlessExplicitlyStopped()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        // 1. Seed reaches natural EOS while pending -> auto-starts first arriving radio track.
        const Track seed1 = env.makeExtTrack("seed-ok", "EOS Seed");
        player->resetQueue({env.localTracks[0], seed1}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        // Trigger natural EOS on the seed while radio request is still in flight.
        env.backend->finished();
        NT_COMPARE(env.backend->state(), PlaybackBackend::State::Stopped);
        const int playsAtEos = env.backend->playCount;

        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        NT_COMPARE(player->queueIndex(), 1);
        NT_COMPARE(player->currentTrack().title, std::string("Radio Pick 1"));
        NT_VERIFY(env.backend->playCount > playsAtEos);

        // 2. User explicitly stops playback while pending -> does NOT auto-start on arrival.
        env.clearGate();
        const Track seed2 = env.makeExtTrack("seed-ok-2", "Stopped Seed");
        player->resetQueue({env.localTracks[0], seed2}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        player->stop();
        NT_COMPARE(env.backend->state(), PlaybackBackend::State::Stopped);
        const int playsAfterStop = env.backend->playCount;

        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_WAIT(40);
        NT_COMPARE(env.backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(env.backend->playCount, playsAfterStop);

        // 3. Same-seed restart after natural EOS while pending preserves natural EOS intent.
        env.clearGate();
        const Track seed3 = env.makeExtTrack("seed-ok-3", "EOS Restart Seed");
        player->resetQueue({env.localTracks[0], seed3}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        env.backend->finished();
        NT_COMPARE(env.backend->state(), PlaybackBackend::State::Stopped);
        const int playsAtEos3 = env.backend->playCount;
        // Double-click / restart on the same seed while still pending.
        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[0], "umber"), "pending"));
        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        NT_COMPARE(player->queueIndex(), 1);
        NT_COMPARE(player->currentTrack().title, std::string("Radio Pick 1"));
        NT_VERIFY(env.backend->playCount > playsAtEos3);
    }

    void collectionOrServiceRadioStartedWhilePendingDiscardsPendingSafely()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        const Track seedFail = env.makeExtTrack("seed-fail", "Failing Seed");
        const Track otherA = env.localTracks[0];
        player->resetQueue({otherA, seedFail}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        // While radio start is pending, start a new catalogue/service radio via installServiceRadio
        // (which uses m_settingDynamicQueue = true and installs its own continuation cursor).
        const auto session = core.extensionHost()->readyTrackSession(seedFail, "radio").value();
        const Track col1 = env.makeExtTrack("col-1", "Collection Track 1");
        const Track col2 = env.makeExtTrack("col-2", "Collection Track 2");
        AppCore::DynamicQueueContinuation cont;
        cont.extensionId = env.extId;
        cont.connection = session.connection;
        cont.kind = "generated";
        cont.nextCursor = "col-cursor-2";
        const Json installed = core.installServiceRadio({col1, col2}, col1.path, session, cont, "umber");
        NT_VERIFY2(!nj::hasField(installed, "error"), installed.dump().c_str());
        NT_VERIFY(core.queueRadioStartJson().is_null());
        NT_COMPARE(player->queue().size(), std::size_t{2});
        NT_COMPARE(player->queue()[0].title, std::string("Collection Track 1"));
        NT_VERIFY(core.m_dynamicQueueContinuation.has_value());
        NT_COMPARE(core.m_dynamicQueueContinuation->nextCursor, std::string("col-cursor-2"));

        // Release failing radio gate -> late failure must NOT overwrite the new collection or clear its cursor.
        env.releaseGate();
        NT_WAIT(80);
        NT_COMPARE(player->queue().size(), std::size_t{2});
        NT_COMPARE(player->queue()[0].title, std::string("Collection Track 1"));
        NT_COMPARE(player->queue()[1].title, std::string("Collection Track 2"));
        NT_VERIFY(core.m_dynamicQueueContinuation.has_value());
        NT_COMPARE(core.m_dynamicQueueContinuation->nextCursor, std::string("col-cursor-2"));
        NT_VERIFY(core.queueRadioStartJson().is_null());
    }

    void doubleClickAndSupersedePreservePreviousQueueAndBacklog()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        // 1. Double-clicking extension-radio-start on the same seed inherits the original 3-track stash.
        const Track seedFail = env.makeExtTrack("seed-fail", "Double Click Seed");
        player->resetQueue({env.localTracks[0], seedFail, env.localTracks[1]}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::vector<std::string> origOccs{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };

        const Json first = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(first, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        const Json second = env.startRadioIpc(player->queue()[0], "umber");
        NT_VERIFY(nj::getBool(second, "pending"));
        NT_VERIFY(nj::getInt64(second, "request_id", 0) > nj::getInt64(first, "request_id", 0));

        env.releaseGate();
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccs[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccs[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccs[2]);

        // 2. Failing after user edit pushes the original queue snapshot to backlog.
        env.clearGate();
        const auto backlogCount = [&] {
            const Json rootObj = core.m_queueSession->loadQueueSnapshotsRoot();
            return nj::getArrayOrEmpty(rootObj, "backlog").size()
                + nj::getArrayOrEmpty(rootObj, "radioBacklog").size();
        };
        const std::size_t beforeFailBacklog = backlogCount();
        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        player->appendTracks({env.localTracks[2]}, "umber");
        env.releaseGate();
        NT_TRY_VERIFY(nj::getString(core.queueRadioStartJson(), "state") == "failed");
        NT_VERIFY(backlogCount() > beforeFailBacklog);

        // 3. Superseding a pending radio start with queue replacement pushes backlog snapshot.
        env.clearGate();
        core.m_queueSession->setQueueIdentity("queue-supersede-test", "queue");
        player->resetQueue({env.localTracks[0], seedFail, env.localTracks[3]}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::size_t beforeSupersedeBacklog = backlogCount();
        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        player->resetQueue({env.localTracks[4]}, 0);
        NT_VERIFY(core.queueRadioStartJson().is_null());
        NT_VERIFY(backlogCount() > beforeSupersedeBacklog);
    }

    void failureOrCancelPreservesEarlierUndoHistory()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        // 1. Append track -> start failing radio -> auto-rollback -> Undo of earlier append succeeds!
        const Track seedFail = env.makeExtTrack("seed-fail", "Seed Fail Undo");
        player->resetQueue({env.localTracks[0], seedFail}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);

        player->appendTracks({env.localTracks[1]}, "umber");
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->undoDepthForActor("umber"), 1);

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        env.releaseGate();
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);

        const Json undoEarlier = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 10);
        NT_VERIFY2(nj::getBool(undoEarlier, "applied"), undoEarlier.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{2});
        NT_COMPARE(player->queue()[0].path, env.localTracks[0].path);
        NT_COMPARE(player->queue()[1].path, seedFail.path);

        // 2. Append track -> start pending radio -> queue-radio-cancel -> Undo of earlier append succeeds!
        env.clearGate();
        player->appendTracks({env.localTracks[2]}, "umber");
        NT_COMPARE(player->queue().size(), std::size_t{3});
        const Json started = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(started, "pending"));
        const Json cancelled = core.dispatchIpcCommand("queue-radio-cancel",
            Json{{"id", nj::getInt64(started, "request_id", 0)}}, "umber", 11);
        NT_VERIFY(nj::getBool(cancelled, "cancelled"));
        NT_VERIFY(nj::getBool(cancelled, "restored"));
        NT_COMPARE(player->queue().size(), std::size_t{3});

        const Json undoAfterCancel = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 12);
        NT_VERIFY2(nj::getBool(undoAfterCancel, "applied"), undoAfterCancel.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{2});
    }

    void singleUndoAfterPlaybackMovesToRadioTrackAndAfterTopUp()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        // 1. Radio arrives -> playback moves to Radio Pick 1 -> Undo succeeds cleanly around active track.
        const Track seedOk = env.makeExtTrack("seed-ok", "Seed Move Playback");
        player->resetQueue({env.localTracks[0], seedOk, env.localTracks[1]}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        env.releaseGate();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        const std::string radioPick1Occ = player->queue()[1].queueOccurrenceId;

        player->playAt(1);
        NT_TRY_COMPARE(player->currentOccurrenceId(), radioPick1Occ);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const int playsBeforeUndo = env.backend->playCount;

        const Json undoAfterMove = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 20);
        NT_VERIFY2(nj::getBool(undoAfterMove, "applied"), undoAfterMove.dump().c_str());
        NT_COMPARE(env.backend->playCount, playsBeforeUndo);
        NT_COMPARE(player->currentOccurrenceId(), radioPick1Occ);
        // Prior rows restored around active Radio Pick 1, while Radio Pick 2 was removed.
        NT_COMPARE(player->queue().size(), std::size_t{4});
        bool hasLocal0 = false, hasSeed = false, hasLocal1 = false, hasPick2 = false;
        for (const Track &t : player->queue()) {
            if (t.path == env.localTracks[0].path) hasLocal0 = true;
            if (t.path == seedOk.path) hasSeed = true;
            if (t.path == env.localTracks[1].path) hasLocal1 = true;
            if (t.title == "Radio Pick 2") hasPick2 = true;
        }
        NT_VERIFY(hasLocal0 && hasSeed && hasLocal1 && !hasPick2);

        // 2. Short radio page triggers immediate radio.next top-up -> single Undo leaves zero stray top-up rows!
        env.clearGate();
        const Track seedShort = env.makeExtTrack("seed-short", "Short Seed");
        player->resetQueue({env.localTracks[0], seedShort, env.localTracks[1]}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::vector<std::string> origOccs{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };

        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        env.releaseGate();
        // Wait for both initial short pick AND automatic radio.next top-up to arrive!
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[1].title, std::string("Short Pick 1"));
        NT_COMPARE(player->queue()[2].title, std::string("Next Radio Pick"));

        const Json undoWithTopUp = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 21);
        NT_VERIFY2(nj::getBool(undoWithTopUp, "applied"), undoWithTopUp.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccs[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccs[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccs[2]);
    }

    void rollbackReSchedulesAutoplayTopUpWhenSeedAtTail()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *player = core.player();

        core.setQueueAutoplay(true);
        const Track seedTail = env.makeExtTrack("seed-ok", "Tail Seed");
        player->resetQueue({env.localTracks[0], seedTail}, 1);
        // Play tail seed so Autoplay would want to top up when unblocked.
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        // Wait for Autoplay request to start while gated.
        NT_TRY_VERIFY(core.dynamicQueueLoading());
        const std::size_t startsBeforeRadio = readLogLines(env.logPath).size();

        // Start extension radio on the tail seed (clears prior m_queueRequest).
        const Json started = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY(nj::getBool(started, "pending"));
        NT_COMPARE(player->queue().size(), std::size_t{1});

        // Cancel pending radio -> rollback must re-schedule maybeTopUpDynamicQueue so Autoplay resumes!
        const Json cancelled = core.dispatchIpcCommand("queue-radio-cancel",
            Json{{"id", nj::getInt64(started, "request_id", 0)}}, "umber", 30);
        NT_VERIFY(nj::getBool(cancelled, "cancelled"));
        NT_VERIFY(nj::getBool(cancelled, "restored"));
        NT_COMPARE(player->queue().size(), std::size_t{2});

        NT_TRY_VERIFY(core.dynamicQueueLoading());
        NT_TRY_VERIFY(readLogLines(env.logPath).size() > startsBeforeRadio + 1);
        env.releaseGate();
        NT_TRY_VERIFY(player->queue().size() > 2);
    }

    void metadataBackfillAndRatingWhilePendingDoNotBlockRollback()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup(/*coreMode=*/true));
        auto &core = env.runtime->core();
        auto *player = core.player();

        std::string sockPath = core.ipc()->serverPath();
        if (sockPath.empty()) {
            sockPath = env.root.filePathString("radio-rate.sock");
            NT_VERIFY2(core.ipc()->listen(sockPath), core.ipc()->lastError().c_str());
        }
        LocalSocketIpcClient client;
        NT_VERIFY(client.connectTo(sockPath));
        const Json hello = client.request("hello", Json{
            {"client_id", "radio-rate-test"},
            {"access_tier", "admin"},
        });
        NT_VERIFY2(nj::getBool(hello, "ok"), hello.dump().c_str());

        // Trigger A: Core-mode metadata backfill (isrc + like_status on stream resolve)
        // triggers patchExtensionIdentity -> queueChanged on the seed while pending.
        // First admit the seed recording into Core (as an earlier play/rating would),
        // then start radio from a non-current row holding a fresh unenriched Track.
        const Track seedMeta = env.makeExtTrack("seed-fail-meta", "Meta Seed");
        player->resetQueue({seedMeta}, 0);
        player->playAt(0);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const Json primeReply = client.request("rate", Json{
            {"path", seedMeta.path},
            {"extension_connection_id", env.connId},
            {"rating", 100},
        });
        NT_VERIFY2(nj::getBool(primeReply, "ok"), primeReply.dump().c_str());
        NT_TRY_VERIFY(player->queue()[0].localCatalogue.has_value());
        const std::string knownRecording = player->queue()[0].localCatalogue->recording;
        NT_VERIFY(!knownRecording.empty());

        const Track otherA = env.makeExtTrack("other-a", "Other A");
        const Track otherB = env.makeExtTrack("other-b", "Other B");
        const Track otherC = env.makeExtTrack("other-c", "Other C");
        const Track otherD = env.makeExtTrack("other-d", "Other D");

        const Track unenrichedSeed = env.makeExtTrack("seed-fail-meta", "Meta Seed");
        NT_VERIFY(!unenrichedSeed.localCatalogue.has_value());
        player->resetQueue({otherA, unenrichedSeed, otherB}, 0);
        player->playAt(0);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::vector<std::string> origOccsA{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };

        const Json startedA = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY2(nj::getBool(startedA, "pending"), startedA.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{1});
        // Wait for media.resolve metadata backfill -> patchExtensionIdentity to enrich the live seed.
        NT_TRY_VERIFY(player->queue()[0].localCatalogue.has_value());
        NT_TRY_COMPARE(player->queue()[0].isrc, std::string("USRC17607839"));
        NT_COMPARE(nj::getString(core.queueRadioStartJson(), "state"), std::string("pending"));

        // Double-click while pending after identity backfill must still inherit the original 3-row stash.
        const Json doubleClickA = env.startRadioIpc(player->queue()[0], "umber");
        NT_VERIFY2(nj::getBool(doubleClickA, "pending"), doubleClickA.dump().c_str());
        NT_COMPARE(nj::getString(core.queueRadioStartJson(), "state"), std::string("pending"));

        // Failing radio must restore all 3 rows AND keep the enriched identity/isrc on the seed.
        env.releaseGate();
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccsA[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccsA[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccsA[2]);
        NT_VERIFY2(player->queue()[1].localCatalogue.has_value(),
                   "Rollback must preserve enriched localCatalogue on the seed");
        NT_COMPARE(player->queue()[1].localCatalogue->recording, knownRecording);
        NT_COMPARE(player->queue()[1].isrc, std::string("USRC17607839"));

        // Trigger B: Core-mode IPC rate on an unenriched seed while radio is pending
        // triggers patchAdmittedExtensionTrack -> patchExtensionIdentity -> queueChanged.
        env.clearGate();

        const Track rateSeed = env.makeExtTrack("seed-fail-rate", "Rate Seed");
        player->resetQueue({otherA, rateSeed, otherC}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::vector<std::string> origOccsB{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };

        const Json startedB = env.startRadioIpc(player->queue()[1], "umber");
        NT_VERIFY2(nj::getBool(startedB, "pending"), startedB.dump().c_str());
        const std::int64_t reqIdB = nj::getInt64(startedB, "request_id", 0);
        NT_VERIFY(reqIdB > 0);
        NT_COMPARE(player->queue().size(), std::size_t{1});

        const Json rateReply = client.request("rate", Json{
            {"path", rateSeed.path},
            {"extension_connection_id", env.connId},
            {"rating", 80},
        });
        NT_VERIFY2(nj::getBool(rateReply, "ok"), rateReply.dump().c_str());
        NT_TRY_VERIFY(player->queue()[0].localCatalogue.has_value());
        const std::string ratedRecording = player->queue()[0].localCatalogue->recording;
        NT_VERIFY(!ratedRecording.empty());
        NT_COMPARE(nj::getString(core.queueRadioStartJson(), "state"), std::string("pending"));

        // Cancelling must restore all 3 rows and preserve the admitted localCatalogue identity.
        const Json cancelB = core.dispatchIpcCommand("queue-radio-cancel", Json{{"id", reqIdB}}, "umber", 41);
        NT_VERIFY2(nj::getBool(cancelB, "cancelled"), cancelB.dump().c_str());
        NT_VERIFY2(nj::getBool(cancelB, "restored"), cancelB.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccsB[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccsB[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccsB[2]);
        NT_VERIFY(player->queue()[1].localCatalogue.has_value());
        NT_COMPARE(player->queue()[1].localCatalogue->recording, ratedRecording);

        // Trigger B2: Failing after IPC rate on seed must also restore all 3 rows and keep identity.
        env.clearGate();
        const Track rateSeed2 = env.makeExtTrack("seed-fail-rate-2", "Rate Seed 2");
        player->resetQueue({otherA, rateSeed2, otherD}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::vector<std::string> origOccsB2{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };
        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        const Json rateReply2 = client.request("rate", Json{
            {"path", rateSeed2.path},
            {"extension_connection_id", env.connId},
            {"rating", 60},
        });
        NT_VERIFY2(nj::getBool(rateReply2, "ok"), rateReply2.dump().c_str());
        NT_TRY_VERIFY(player->queue()[0].localCatalogue.has_value());
        NT_TRY_COMPARE(player->queue()[0].effectiveRating0To100, 60);
        const std::string ratedRecording2 = player->queue()[0].localCatalogue->recording;
        env.releaseGate();
        NT_TRY_VERIFY(core.queueRadioStartJson().is_null() && player->queue().size() == 3);
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccsB2[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccsB2[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccsB2[2]);
        NT_VERIFY(player->queue()[1].localCatalogue.has_value());
        NT_COMPARE(player->queue()[1].localCatalogue->recording, ratedRecording2);
        NT_COMPARE(player->queue()[1].effectiveRating0To100, 60);

        // Trigger C: Undo while pending after IPC rate on seed must preserve BOTH
        // localCatalogue AND effectiveRating0To100 (never reverting rating to -1).
        env.clearGate();
        const Track rateSeed3 = env.makeExtTrack("seed-fail-rate-3", "Rate Seed 3");
        player->resetQueue({otherA, rateSeed3, otherB}, 1);
        player->playAt(1);
        NT_TRY_COMPARE(env.backend->state(), PlaybackBackend::State::Playing);
        const std::vector<std::string> origOccsC{
            player->queue()[0].queueOccurrenceId,
            player->queue()[1].queueOccurrenceId,
            player->queue()[2].queueOccurrenceId,
        };
        NT_VERIFY(nj::getBool(env.startRadioIpc(player->queue()[1], "umber"), "pending"));
        const Json rateReply3 = client.request("rate", Json{
            {"path", rateSeed3.path},
            {"extension_connection_id", env.connId},
            {"rating", 80},
        });
        NT_VERIFY2(nj::getBool(rateReply3, "ok"), rateReply3.dump().c_str());
        NT_TRY_VERIFY(player->queue()[0].localCatalogue.has_value());
        NT_TRY_COMPARE(player->queue()[0].effectiveRating0To100, 80);
        const std::string ratedRecording3 = player->queue()[0].localCatalogue->recording;
        const Json undoC = core.dispatchIpcCommand("queue-undo", Json::object(), "umber", 42);
        NT_VERIFY2(nj::getBool(undoC, "applied"), undoC.dump().c_str());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[0].queueOccurrenceId, origOccsC[0]);
        NT_COMPARE(player->queue()[1].queueOccurrenceId, origOccsC[1]);
        NT_COMPARE(player->queue()[2].queueOccurrenceId, origOccsC[2]);
        NT_VERIFY(player->queue()[1].localCatalogue.has_value());
        NT_COMPARE(player->queue()[1].localCatalogue->recording, ratedRecording3);
        NT_COMPARE(player->queue()[1].effectiveRating0To100, 80);
        client.close();
    }

    void detachObservedQueueRemovesPersistedLink()
    {
        RadioTestEnv env;
        NT_VERIFY(env.setup());
        auto &core = env.runtime->core();
        auto *session = core.m_queueSession;
        NT_VERIFY(session != nullptr);

        const Json fakeObserved{
            {"base", Json{{"id", "obs-pl-1"}, {"version", "v1"}, {"title", "Observed"}}},
            {"version", "v1"},
            {"order", Json::array()},
        };
        session->m_observed = fakeObserved;
        session->m_savedObserved = fakeObserved;
        NT_VERIFY(core.settings()->setSetting("queue.observed", fakeObserved.dump()));
        NT_VERIFY(!core.settings()->setting("queue.observed").empty());

        NT_VERIFY(session->detachObservedQueue());
        NT_VERIFY(!session->hasObservedLink());
        NT_COMPARE(core.settings()->setting("queue.observed"), std::string{});
    }

    void corePlaylistsWarmCacheAndTracksSnapshotPaging()
    {
        using namespace muzaiten::domain;
        using namespace muzaiten::musicdata;

        nt::TempDir root{"muzaiten-pl-cache-"};
        NT_VERIFY(root.isValid());
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", root.pathString());

        const auto genId = GenerationId::mint();
        const auto pairRes = HistoryPath::checked(AppPaths::resolveProfile(), genId);
        NT_VERIFY2(pairRes.has_value(), pairRes.has_value() ? "" : pairRes.error().detail.c_str());
        const auto pair = *pairRes;

        // Seed a real Core generation with 2 playlists (one with 5 items).
        std::string seededPlaylistCoreId;
        std::string secondPlaylistCoreId;
        {
            bool opened = false;
            std::string openErr;
            DomainCoordinator owner(pair, DomainOpen::InitializePair, [&](CoreResult<void> res) {
                opened = res.has_value();
                if (!res) openErr = res.error().detail;
            });
            NT_VERIFY2(nt::waitFor([&] { return opened || !openErr.empty(); }, 5000), openErr.c_str());
            NT_VERIFY(opened);

            nj::AliveGuard submitGuard;
            const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
                std::optional<CoreResult<CoreCommandOutcome>> out;
                const auto req = owner.submit(submitGuard.token(), std::move(cmd),
                    [&](CoreResult<CoreCommandOutcome> res) {
                        out = std::move(res);
                    });
                NT_VERIFY2(req.has_value(), req.has_value() ? "" : req.error().detail.c_str());
                NT_VERIFY(nt::waitFor([&] { return out.has_value(); }, 5000));
                return std::move(*out);
            };

            std::vector<PlaylistOccurrenceInput> occs;
            for (int i = 0; i < 5; ++i) {
                PlaylistItem item;
                item.status = PlaylistItemStatus::Pending;
                item.sourceText = "Song " + std::to_string(i + 1);
                item.titleSnapshot = "Song " + std::to_string(i + 1);
                item.artistSnapshot = "Cache Artist";
                item.albumSnapshot = "Cache Album";
                item.durationMs = 180000 + i * 1000;
                occs.push_back(LocalCatalogue::playlistInput(item));
            }
            const auto pl1 = submitSync(muzaiten::domain::CoreCommand{
                "pl-seed-1",
                PlaylistCommand{CreatePlaylist{"Alpha Mix", "First", "manual", "private", false, false, std::move(occs)}},
                {},
            });
            NT_VERIFY2(pl1.has_value(), pl1.has_value() ? "" : pl1.error().detail.c_str());
            seededPlaylistCoreId = pl1->playlistId.value_or(std::string{});
            NT_VERIFY(!seededPlaylistCoreId.empty());

            const auto pl2 = submitSync(muzaiten::domain::CoreCommand{
                "pl-seed-2",
                PlaylistCommand{CreatePlaylist{"Beta Mix", "Second", "manual", "private", false, false, {}}},
                {},
            });
            NT_VERIFY2(pl2.has_value(), pl2.has_value() ? "" : pl2.error().detail.c_str());
            secondPlaylistCoreId = pl2->playlistId.value_or(std::string{});
            NT_VERIFY(!secondPlaylistCoreId.empty());

            bool closed = false;
            owner.close([&] { closed = true; });
            NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));
        }

        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start({}, 10000, &genId), runtime.startupError().c_str());
        auto &core = runtime.core();
        auto *ipcV2 = core.runtimeIpcV2();
        NT_VERIFY(ipcV2 != nullptr);

        // Connect to the runtime's IPC unix socket so deferred + sync replies use real wire path.
        std::string sockPath = core.ipc()->serverPath();
        if (sockPath.empty()) {
            sockPath = root.filePathString("runtime-cache.sock");
            NT_VERIFY2(core.ipc()->listen(sockPath), core.ipc()->lastError().c_str());
        }

        LocalSocketIpcClient client;
        NT_VERIFY(client.connectTo(sockPath));
        const Json hello = client.request("hello", Json{
            {"client_id", "playlist-cache-test"},
            {"access_tier", "admin"},
        });
        NT_VERIFY2(nj::getBool(hello, "ok"), hello.dump().c_str());

        // 1. Lazy warm-up after markStartupComplete() warms Core playlists-list RAM cache.
        NT_TRY_VERIFY(ipcV2->isCorePlaylistsListCacheWarmForTest());
        const std::uint64_t workerCallsBeforeListHit = ipcV2->corePlaylistsWorkerCallsForTest();
        const Json listHit = client.request("playlists-list", Json::object());
        NT_VERIFY2(nj::getBool(listHit, "ok"), listHit.dump().c_str());
        NT_COMPARE(nj::getInt(listHit, "total_count", 0), 2);
        NT_VERIFY2(ipcV2->corePlaylistsListCacheHitsForTest() >= 1, "Expected playlists-list RAM cache hit");
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsBeforeListHit);

        // 2. Mutation via IPC invalidates cache immediately and returns fresh count.
        const Json created = client.request("playlist-create", Json{{"name", "Gamma Mix"}});
        NT_VERIFY2(nj::getBool(created, "ok"), created.dump().c_str());
        const std::uint64_t hitsBeforeMiss = ipcV2->corePlaylistsListCacheHitsForTest();
        const std::uint64_t workerBeforeMiss = ipcV2->corePlaylistsWorkerCallsForTest();
        const Json listAfterCreate = client.request("playlists-list", Json::object());
        NT_VERIFY2(nj::getBool(listAfterCreate, "ok"), listAfterCreate.dump().c_str());
        NT_COMPARE(nj::getInt(listAfterCreate, "total_count", 0), 3);
        NT_COMPARE(ipcV2->corePlaylistsListCacheHitsForTest(), hitsBeforeMiss);
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerBeforeMiss + 1);
        // Next read hits warm cache again with zero worker dispatch.
        const Json listHit2 = client.request("playlists-list", Json::object());
        NT_VERIFY(nj::getBool(listHit2, "ok"));
        NT_COMPARE(ipcV2->corePlaylistsListCacheHitsForTest(), hitsBeforeMiss + 1);
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerBeforeMiss + 1);

        // 3. Direct Core write advancing commit epoch invalidates cache immediately.
        {
            nj::AliveGuard directGuard;
            std::optional<CoreResult<CoreCommandOutcome>> out;
            const auto req = core.m_catalogueOwner->submit(directGuard.token(), muzaiten::domain::CoreCommand{
                "pl-direct-3",
                PlaylistCommand{CreatePlaylist{"External Mix", "Direct Core write", "manual", "private", false, false, {}}},
                {},
            }, [&](CoreResult<CoreCommandOutcome> res) {
                out = std::move(res);
            });
            NT_VERIFY(req.has_value());
            NT_VERIFY(nt::waitFor([&] { return out.has_value(); }, 5000));
            NT_VERIFY(out->has_value());
            const Json listAfterDirect = client.request("playlists-list", Json::object());
            NT_VERIFY2(nj::getBool(listAfterDirect, "ok"), listAfterDirect.dump().c_str());
            NT_COMPARE(nj::getInt(listAfterDirect, "total_count", 0), 4);
        }

        // 4. playlist-tracks paging reuses cached snapshot across pages with zero worker calls.
        const std::uint64_t trackHits0 = ipcV2->corePlaylistTracksCacheHitsForTest();
        const std::uint64_t workerCallsBeforePage1 = ipcV2->corePlaylistsWorkerCallsForTest();
        const Json page1 = client.request("playlist-tracks", Json{
            {"core_id", seededPlaylistCoreId},
            {"offset", 0},
            {"limit", 2},
        });
        NT_VERIFY2(nj::getBool(page1, "ok"), page1.dump().c_str());
        NT_COMPARE(nj::getInt(page1, "total_count", 0), 5);
        NT_COMPARE(nj::getArrayOrEmpty(page1, "items").size(), std::size_t{2});
        const std::string basis1 = nj::getString(page1, "playlist_basis");
        NT_VERIFY(!basis1.empty());
        NT_COMPARE(ipcV2->corePlaylistTracksCacheHitsForTest(), trackHits0);
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsBeforePage1 + 1);

        const std::int64_t pl1NumericId = nj::getInt64(nj::getObjectOrEmpty(page1, "playlist"), "id", 0);
        NT_VERIFY(pl1NumericId > 0);
        // Conflicting core_id and numeric id must match core_id consistently on both cold and warm hits.
        const Json conflictingCold = client.request("playlist-tracks", Json{
            {"core_id", secondPlaylistCoreId},
            {"id", pl1NumericId},
            {"offset", 0},
            {"limit", 2},
        });
        NT_VERIFY2(nj::getBool(conflictingCold, "ok"), conflictingCold.dump().c_str());
        NT_COMPARE(nj::getInt(conflictingCold, "total_count", -1), 0);
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(conflictingCold, "playlist"), "core_id"), secondPlaylistCoreId);
        const Json conflictingWarm = client.request("playlist-tracks", Json{
            {"core_id", secondPlaylistCoreId},
            {"id", pl1NumericId},
            {"offset", 0},
            {"limit", 2},
        });
        NT_VERIFY2(nj::getBool(conflictingWarm, "ok"), conflictingWarm.dump().c_str());
        NT_COMPARE(nj::getInt(conflictingWarm, "total_count", -1), 0);
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(conflictingWarm, "playlist"), "core_id"), secondPlaylistCoreId);
        const std::uint64_t trackHitsAfterConflict = ipcV2->corePlaylistTracksCacheHitsForTest();
        const std::uint64_t workerCallsAfterConflict = ipcV2->corePlaylistsWorkerCallsForTest();
        NT_COMPARE(trackHitsAfterConflict, trackHits0 + 1);
        NT_COMPARE(workerCallsAfterConflict, workerCallsBeforePage1 + 2);

        const Json page2 = client.request("playlist-tracks", Json{
            {"core_id", seededPlaylistCoreId},
            {"offset", 2},
            {"limit", 2},
        });
        NT_VERIFY2(nj::getBool(page2, "ok"), page2.dump().c_str());
        NT_COMPARE(nj::getArrayOrEmpty(page2, "items").size(), std::size_t{2});
        NT_COMPARE(nj::getString(page2, "playlist_basis"), basis1);
        NT_COMPARE(ipcV2->corePlaylistTracksCacheHitsForTest(), trackHitsAfterConflict + 1);
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsAfterConflict);

        const Json page3 = client.request("playlist-tracks", Json{
            {"core_id", seededPlaylistCoreId},
            {"offset", 4},
            {"limit", 2},
        });
        NT_VERIFY2(nj::getBool(page3, "ok"), page3.dump().c_str());
        NT_COMPARE(nj::getArrayOrEmpty(page3, "items").size(), std::size_t{1});
        NT_COMPARE(nj::getString(page3, "playlist_basis"), basis1);
        NT_COMPARE(ipcV2->corePlaylistTracksCacheHitsForTest(), trackHitsAfterConflict + 2);
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsAfterConflict);

        // 5. Main event loop MUST NOT block during an active PortableReadBarrier on a background thread.
        {
            std::atomic<bool> barrierEntered{false};
            std::atomic<bool> releaseBarrier{false};
            std::jthread barrierThread([&, coreFile = pair.corePath().filePath()](std::stop_token stop) {
                PortableReadBarrier barrier(coreFile);
                barrierEntered.store(true, std::memory_order_release);
                while (!stop.stop_requested() && !releaseBarrier.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            });
            NT_VERIFY(nt::waitFor([&] { return barrierEntered.load(std::memory_order_acquire); }, 5000));
            const std::uint64_t listHitsBeforeBarrier = ipcV2->corePlaylistsListCacheHitsForTest();
            const std::uint64_t trackHitsBeforeBarrier = ipcV2->corePlaylistTracksCacheHitsForTest();
            const std::uint64_t workerCallsBeforeBarrier = ipcV2->corePlaylistsWorkerCallsForTest();
            const Json duringBarrierList = client.request("playlists-list", Json::object(), 1000);
            const Json duringBarrierTracks = client.request("playlist-tracks", Json{
                {"core_id", seededPlaylistCoreId},
                {"offset", 0},
                {"limit", 2},
            }, 1000);
            NT_VERIFY2(nj::getBool(duringBarrierList, "ok"), duringBarrierList.dump().c_str());
            NT_VERIFY2(nj::getBool(duringBarrierTracks, "ok"), duringBarrierTracks.dump().c_str());
            NT_COMPARE(ipcV2->corePlaylistsListCacheHitsForTest(), listHitsBeforeBarrier + 1);
            NT_COMPARE(ipcV2->corePlaylistTracksCacheHitsForTest(), trackHitsBeforeBarrier + 1);
            NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsBeforeBarrier);
            releaseBarrier.store(true, std::memory_order_release);
        }

        // 6. Playlist edit invalidates snapshot cache and changes playlist_basis.
        const std::string firstItemOcc = nj::getString(nj::getArrayOrEmpty(page1, "items").at(0), "occurrence_id");
        NT_VERIFY(!firstItemOcc.empty());
        const Json rmReply = client.request("playlist-remove-items", Json{
            {"core_id", seededPlaylistCoreId},
            {"occurrence_ids", Json::array({firstItemOcc})},
            {"expected_basis", basis1},
        });
        NT_VERIFY2(nj::getBool(rmReply, "ok"), rmReply.dump().c_str());
        const std::uint64_t trackHitsBeforeRefresh = ipcV2->corePlaylistTracksCacheHitsForTest();
        const Json pageAfterEdit = client.request("playlist-tracks", Json{
            {"core_id", seededPlaylistCoreId},
            {"offset", 0},
            {"limit", 2},
        });
        NT_VERIFY2(nj::getBool(pageAfterEdit, "ok"), pageAfterEdit.dump().c_str());
        NT_COMPARE(nj::getInt(pageAfterEdit, "total_count", 0), 4);
        NT_VERIFY(nj::getString(pageAfterEdit, "playlist_basis") != basis1);
        NT_COMPARE(ipcV2->corePlaylistTracksCacheHitsForTest(), trackHitsBeforeRefresh);

        // 7. Opening every other playlist keeps the first one cached.
        const auto openTracks = [&](const std::string &playlistCoreId) {
            return client.request("playlist-tracks", Json{
                {"core_id", playlistCoreId},
                {"offset", 0},
                {"limit", 2},
            });
        };
        const Json allPlaylists = client.request("playlists-list", Json::object());
        NT_VERIFY2(nj::getBool(allPlaylists, "ok"), allPlaylists.dump().c_str());
        std::vector<std::string> playlistCoreIds{seededPlaylistCoreId};
        for (const auto &entry : nj::getArrayOrEmpty(allPlaylists, "playlists")) {
            const std::string playlistCoreId = nj::getString(entry, "core_id");
            NT_VERIFY(!playlistCoreId.empty());
            if (playlistCoreId != seededPlaylistCoreId) playlistCoreIds.push_back(playlistCoreId);
        }
        NT_COMPARE(playlistCoreIds.size(), std::size_t{4});
        for (const auto &playlistCoreId : playlistCoreIds) {
            const Json opened = openTracks(playlistCoreId);
            NT_VERIFY2(nj::getBool(opened, "ok"), opened.dump().c_str());
        }
        NT_COMPARE(ipcV2->corePlaylistTracksCacheEntriesForTest(), std::size_t{4});
        const std::uint64_t hitsBeforeReturn = ipcV2->corePlaylistTracksCacheHitsForTest();
        const std::uint64_t workerCallsBeforeReturn = ipcV2->corePlaylistsWorkerCallsForTest();
        const Json returned = openTracks(seededPlaylistCoreId);
        NT_VERIFY2(nj::getBool(returned, "ok"), returned.dump().c_str());
        NT_COMPARE(nj::getInt(returned, "total_count", 0), 4);
        NT_COMPARE(nj::getString(returned, "playlist_basis"), nj::getString(pageAfterEdit, "playlist_basis"));
        NT_COMPARE(ipcV2->corePlaylistTracksCacheHitsForTest(), hitsBeforeReturn + 1);
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsBeforeReturn);

        // 8. The byte limit evicts older playlists and always keeps the newest.
        ipcV2->invalidateCorePlaylistTracksCache();
        ipcV2->setCorePlaylistTracksCacheByteLimitForTest(1);
        NT_VERIFY(nj::getBool(openTracks(secondPlaylistCoreId), "ok"));
        NT_VERIFY(nj::getBool(openTracks(seededPlaylistCoreId), "ok"));
        NT_COMPARE(ipcV2->corePlaylistTracksCacheEntriesForTest(), std::size_t{1});
        const std::uint64_t workerCallsAtLimit = ipcV2->corePlaylistsWorkerCallsForTest();
        NT_VERIFY(nj::getBool(openTracks(seededPlaylistCoreId), "ok"));
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsAtLimit);
        NT_VERIFY(nj::getBool(openTracks(secondPlaylistCoreId), "ok"));
        NT_COMPARE(ipcV2->corePlaylistsWorkerCallsForTest(), workerCallsAtLimit + 1);

        client.close();
    }
};

NT_MAIN(ImmediateRadioAndPlaylistCacheTest)
